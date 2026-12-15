#include "mcpclient.h"

#include "linux_sandbox.h"
#include "macos_sandbox.h"
#include "tool.h"
#include "tool_utils.h"
#include "windows_sandbox.h"

#include "llamatr.h"

#include <projectexplorer/projectmanager.h>

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>

#include <utils/filepath.h>

#include <limits>
#include <utility>

namespace LlamaCpp::Tools {

Q_LOGGING_CATEGORY(lmcp, "llama.cpp.mcp", QtInfoMsg)

namespace {

// The MCP protocol version spoken to the servers.
constexpr char kProtocolVersion[] = "2025-06-18";

// Transfer timeouts (no data for that long aborts the request). Protocol requests are answered right away;
// tool calls may run a long time and can be stopped with Esc, so their timeout is only a safety net.
constexpr int kRequestTimeoutMs = 30 * 1000;
// A failed connection is retried with an exponentially backing-off delay
// (capped), so a server that keeps dying does not retry every few seconds forever.
constexpr int kReconnectDelayMs = 5 * 1000;
constexpr int kMaxReconnectDelayMs = 5 * 60 * 1000;
// The child's stderr tail kept for diagnostics.
constexpr int kErrTailMax = 4 * 1024;
// A single NDJSON line larger than this is dropped, so a child that never
// emits a newline cannot grow the buffer without bound.
constexpr int kMaxStdioLine = 8 * 1024 * 1024;
// Cap on the bytes queued for the child's stdin: a server that stops reading
// must not grow the write buffer without bound.
constexpr qint64 kMaxStdioWrite = 8 * 1024 * 1024;
// A bound on the pages of a paginated tools/list, so a buggy server that
// always hands out a nextCursor cannot keep the client fetching forever.
constexpr int kMaxToolListPages = 100;

QJsonObject rpcRequest(quint32 id, const QString &method, const QJsonObject &params)
{
    QJsonObject message;
    message["jsonrpc"] = QStringLiteral("2.0");
    message["id"] = int(id);
    message["method"] = method;
    message["params"] = params;
    return message;
}

// Expands a leading "~" (like cleanSandboxDirs()); cleanedPath() does not.
QString expandHome(const QString &path)
{
    const QString home = QDir::homePath();
    if (path == QLatin1String("~"))
        return home;
    if (path.startsWith(QLatin1String("~/")))
        return home + path.mid(1);
    return path;
}

// Renders an MCP image or audio content part as a single-line base64 data URI
// (wrapped base64 is joined); empty when the part carries no usable media.
QString mediaPartToDataUri(const QJsonObject &part)
{
    const QString mime = part.value(QStringLiteral("mimeType")).toString();
    QString data = part.value(QStringLiteral("data")).toString();
    data.remove(QRegularExpression(QStringLiteral("\\s")));
    if (mime.isEmpty() || data.isEmpty())
        return {};
    return QStringLiteral("data:") + mime + QStringLiteral(";base64,") + data;
}

//! The platform sandbox wrapper for a stdio MCP server (the bash-tool policy).
struct McpSandboxSpec
{
    QString program;
    QStringList arguments;
    bool commandIncluded = false; // the arguments already carry the command
    QString error; // non-empty when the sandbox is requested but unavailable
};

// The per-server override decides; without one the global "Sandbox commands"
// setting decides. HTTP servers are remote by definition and never sandboxed.
bool mcpServerSandboxRequested(const McpServerConfig &config)
{
    if (!config.isStdio())
        return false;
    if (config.sandbox.has_value())
        return *config.sandbox;
    return sandboxEnabled(ProjectExplorer::ProjectManager::startupProject());
}

McpSandboxSpec mcpSandboxSpec(const McpServerConfig &config,
                              const QString &cwd,
                              const QProcessEnvironment &env)
{
#if defined(Q_OS_WIN)
    const WindowsSandboxSpec windows
        = windowsMcpSandboxSpec(cwd, env, config.command, config.args);
    return { windows.program, windows.arguments, true, windows.error };
#elif defined(Q_OS_MACOS)
    const Utils::FilePath exe
        = Utils::FilePath::fromUserInput(QStandardPaths::findExecutable("sandbox-exec"));
    if (!exe.exists())
        return { {}, {}, false,
                 Tr::tr("The sandbox-exec executable was not found; "
                        "sandboxing is unavailable on this system.") };
    return { exe.toUserOutput(), { QStringLiteral("-p"), macSandboxProfile(cwd) }, false, {} };
#else
    const LinuxSandboxSpec linux = linuxSandboxSpec(cwd);
    return { linux.program, linux.arguments, false, linux.error };
#endif
}

} // namespace

// No "destroyed" handler aborting pending replies: replies are children of the QNetworkAccessManager
// member, destroyed before the QObject base emits destroyed, so it would read freed state.
McpClient::McpClient(QObject *parent)
    : QObject(parent)
{
    m_reconnectTimer.setSingleShot(true);
    m_reconnectTimer.setInterval(kReconnectDelayMs);
    connect(&m_reconnectTimer, &QTimer::timeout, this, [this] {
        if (m_state == State::Disconnected && m_config.isValid())
            startHandshake();
    });
}

McpClient::~McpClient()
{
    // A stdio child outliving the client would warn (and orphan); kill it
    // quietly, so the finished handler does not fail() during destruction.
    killStdioProcess(/*quiet=*/true);
}

void McpClient::connectTo(const McpServerConfig &config)
{
    if (config.isStdio() && !config.url.toString().isEmpty())
        qCWarning(lmcp) << "MCP server" << config.name
                        << "carries both a command and a URL; the URL is ignored"
                           "(the server runs as stdio).";

    // An identical config is a no-op, except after a permanent failure:
    // re-handshake so a fixed environment recovers without a config edit.
    const bool retryPermanentFailure = config == m_config && m_permanentFailure
                                       && m_state == State::Disconnected;
    if (config == m_config && !retryPermanentFailure)
        return;

    m_config = config;
    m_reconnectTimer.stop();
    m_reconnectAttempts = 0;

    // Drop any in-flight state; startHandshake() re-establishes everything.
    // Disconnected *before* the kill, so the child's finished handler does not
    // report the deliberate kill as a failure.
    m_sessionId.clear();
    m_state = State::Disconnected;
    killStdioProcess();

    failPending(Tr::tr("The MCP server configuration changed."));
    const bool hadTools = !m_tools.isEmpty();
    m_tools.clear();
    m_toolNames.clear();
    emit connectedChanged();
    if (hadTools)
        emit toolsChanged();

    startHandshake();
}

void McpClient::startHandshake()
{
    m_sessionId.clear();
    m_permanentFailure = false;
    m_toolListRetried = false;
    m_toolListPage.clear();
    ++m_toolListGeneration; // a new handshake supersedes any in-flight/queued
                            // tools/list responses (and the empty-list retry timer)
    m_state = State::Handshaking;
    emit connectedChanged();

    qCInfo(lmcp) << "Connecting to MCP server" << m_config.endpointDescription();

    if (m_config.isStdio()) {
        startStdioProcess();
        return; // the handshake goes out once the process started
    }
    sendInitialize();
}

void McpClient::sendInitialize()
{
    QJsonObject params;
    params["protocolVersion"] = QLatin1String(kProtocolVersion);
    params["capabilities"] = QJsonObject();
    QJsonObject clientInfo;
    clientInfo["name"] = QStringLiteral("llama.qtcreator");
    clientInfo["title"] = QStringLiteral("llama.qtcreator (Qt Creator)");
    clientInfo["version"] = QStringLiteral("1.0");
    params["clientInfo"] = clientInfo;

    sendRequest(QStringLiteral("initialize"), params,
                [this](const QJsonObject &response) {
                    if (response.isEmpty()) {
                        fail(Tr::tr("Cannot reach the MCP server."));
                        return;
                    }

                    if (response.contains("error")) {
                        fail(Tr::tr("MCP initialize failed: %1")
                                  .arg(response["error"].toObject()["message"].toString()));
                        return;
                    }

                    // The connection works again; the reconnect backoff starts over.
                    m_reconnectAttempts = 0;
                    m_lastError.clear();
                    // The stderr tail is from the failed run(s); a healthy
                    // connection must not keep reporting it as "last error".
                    m_errTail.clear();

                    // Announce that the client is ready (no response expected).
                    sendNotification(QStringLiteral("notifications/initialized"), QJsonObject());

                    // Discover the available tools.
                    requestToolList();
                });
}

void McpClient::requestToolList(const QString &cursor)
{
    if (m_state != State::Ready && m_state != State::Handshaking)
        return;

    // A cursor-less call starts a fresh pagination run; a call with a cursor
    // continues the one in progress.
    if (cursor.isEmpty()) {
        m_toolListPage.clear();
        m_toolListPages = 0;
        ++m_toolListGeneration; // a fresh run; stale page responses are dropped
    }
    const int generation = m_toolListGeneration;

    QJsonObject params;
    if (!cursor.isEmpty())
        params[QStringLiteral("cursor")] = cursor;

    sendRequest(QStringLiteral("tools/list"),
                params,
                [this, generation](const QJsonObject &listResponse) {
                    if (generation != m_toolListGeneration)
                        return; // a newer tools/list run superseded this one
                    if (listResponse.isEmpty()) {
                        fail(Tr::tr("Cannot reach the MCP server."));
                        return;
                    }

                    if (listResponse.contains("error")) {
                        fail(Tr::tr("MCP tools/list failed: %1")
                                  .arg(listResponse["error"].toObject()["message"]
                                           .toString()));
                        return;
                    }

                    QJsonObject result = listResponse["result"].toObject();
                    const QJsonArray tools = result["tools"].toArray();
                    for (const QJsonValue &v : tools) {
                        const QJsonObject t = v.toObject();
                        McpToolInfo info;
                        info.name = t["name"].toString();
                        info.description = t["description"].toString();
                        info.inputSchema = t["inputSchema"].toObject();
                        if (!info.name.isEmpty())
                            m_toolListPage.append(info);
                    }

                    // A paginated list: fetch the next page before publishing
                    // (bounded, so a server that never stops paginating cannot
                    // loop forever).
                    const QString nextCursor
                        = result.value(QStringLiteral("nextCursor")).toString();
                    if (!nextCursor.isEmpty() && ++m_toolListPages < kMaxToolListPages) {
                        requestToolList(nextCursor);
                        return;
                    }
                    if (!nextCursor.isEmpty())
                        qCWarning(lmcp) << "MCP server paginated tools/list past"
                                        << kMaxToolListPages << "pages; stopping and"
                                        << "publishing what was collected.";

                    m_state = State::Ready;
                    setTools(m_toolListPage);
                    m_toolListPage.clear();

                    if (m_tools.isEmpty()) {
                        // Tool registration can lag behind the handshake; re-request once
                        // after a short delay so a late registration is not missed.
                        if (!m_toolListRetried) {
                            m_toolListRetried = true;
                            qCInfo(lmcp) << "MCP server reported no tools; "
                                         << "retrying tools/list once after 1 s.";
                            // Guarded so a reconfig (or another retry) in the
                            // meantime does not send a stale tools/list into a
                            // fresh handshake.
                            QTimer::singleShot(1000, this, [this, generation] {
                                if (generation != m_toolListGeneration)
                                    return;
                                requestToolList();
                            });
                        }
                        return;
                    }

                    qCInfo(lmcp).noquote()
                        << "Connected to MCP server" << m_config.endpointDescription()
                        << "with" << m_tools.size() << "tools:"
                        << m_toolNames.values().join(", ");
                });
}

void McpClient::disconnectFromServer()
{
    m_reconnectTimer.stop();
    if (m_state == State::Disconnected && !m_process)
        return;

    m_state = State::Disconnected;
    m_sessionId.clear();
    // A deliberate disconnect is not a failure; stale diagnostics must not linger.
    m_lastError.clear();
    m_errTail.clear();
    killStdioProcess();
    failPending(Tr::tr("Connection to the MCP server was closed."));

    const bool hadTools = !m_tools.isEmpty();
    m_tools.clear();
    m_toolNames.clear();

    emit connectedChanged();
    if (hadTools)
        emit toolsChanged();

    qCInfo(lmcp) << "Disconnected from MCP server";
}

McpToolInfo McpClient::toolInfo(const QString &name) const
{
    for (const McpToolInfo &info : m_tools) {
        if (info.name == name)
            return info;
    }
    return {};
}

QString McpClient::diagnostics() const
{
    QString out = m_lastError;
    if (!m_errTail.trimmed().isEmpty()) {
        if (!out.isEmpty())
            out += QStringLiteral("; ");
        out += Tr::tr("last stderr: ") + m_errTail.trimmed();
    }
    if (m_sandboxed && !out.isEmpty())
        out += Tr::tr("Hint: the sandbox gives the server a read-only system and no network;"
                      " a server needing a writable package cache (npx, uvx) or the network"
                      " fails until its sandbox override is turned off.");
    return out;
}

quint32 McpClient::callTool(const QString &name, const QJsonObject &arguments, ToolCallback callback)
{
    if (m_state != State::Ready) {
        callback(Tr::tr("The MCP server is not available. Check that the server "
                        "is running and reachable, then try again."),
                 false);
        return 0;
    }

    QJsonObject params;
    params["name"] = name;
    params["arguments"] = arguments;

    const quint32 requestId = m_nextRequestId++;
    m_pendingToolCalls.insert(requestId, std::move(callback));
    // Note: this closure's m_pending entry is already erased by the time it
    // runs (see the transport dispatch below), so no removal is needed here.
    m_pending[requestId] = [this, requestId, name](const QJsonObject &response) {
        const ToolCallback cb = m_pendingToolCalls.take(requestId);

        if (response.contains("error")) {
            if (cb)
                cb(Tr::tr("MCP tool \"%1\" failed: %2")
                           .arg(name,
                                response["error"].toObject()["message"].toString()),
                   false);
            return;
        }

        QJsonObject result = response["result"].toObject();
        const bool isError = result["isError"].toBool(false);

        // Concatenate the text parts; the first image rides along as a real
        // image attachment. Extra media is only noted (base64 in text = tokens).
        QString output;
        QString imageDataUrl;
        int extraMediaCount = 0;
        QStringList parts;
        const QJsonArray content = result["content"].toArray();
        for (const QJsonValue &v : content) {
            const QJsonObject item = v.toObject();
            const QString type = item["type"].toString();
            if (type == QLatin1String("text")) {
                parts << item["text"].toString();
            } else if (type == QLatin1String("image") || type == QLatin1String("audio")) {
                const QString dataUrl = mediaPartToDataUri(item);
                if (dataUrl.isEmpty())
                    continue;
                if (type == QLatin1String("image") && imageDataUrl.isEmpty())
                    imageDataUrl = dataUrl;
                else
                    ++extraMediaCount;
            }
        }
        output = parts.join(QLatin1Char('\n'));
        if (extraMediaCount > 0) {
            if (!output.isEmpty())
                output += QLatin1Char('\n');
            output += Tr::tr("(The server returned %1 more media part(s); only the"
                             " first image is attached.)")
                          .arg(extraMediaCount);
        }

        // Fall back to the compact JSON in case the tool returned no
        // human-readable text content.
        if (output.isEmpty() && !result.isEmpty())
            output = QString::fromUtf8(
                QJsonDocument(result).toJson(QJsonDocument::Compact));
        if (!imageDataUrl.isEmpty())
            output = toolResultWithImage(output, imageDataUrl);

        qCDebug(lmcp).noquote() << "MCP tool" << name << "finished, isError:" << isError;

        if (cb)
            cb(output, !isError);
    };

    // The per-call timeout (the server's configured one); when it fires the
    // call is cancelled and the server told to abandon the work. Captured now,
    // so a later config change cannot alter the message.
    const int timeoutMs = m_config.timeoutMs;
    QTimer::singleShot(timeoutMs, this, [this, requestId, name, timeoutMs] {
        if (!m_pendingToolCalls.contains(requestId))
            return;
        cancelToolCall(requestId,
                       Tr::tr("MCP tool \"%1\" timed out after %2 seconds.")
                           .arg(name)
                           .arg(timeoutMs / 1000));
    });

    const QJsonObject request = rpcRequest(requestId, QStringLiteral("tools/call"), params);
    if (m_config.isStdio()) {
        if (!writeStdio(request)) {
            m_pending.remove(requestId);
            const ToolCallback cb = m_pendingToolCalls.take(requestId);
            if (cb)
                cb(Tr::tr("MCP tool \"%1\" failed: the connection to the server "
                          "was closed.")
                       .arg(name),
                   false);
            return 0; // the callback already ran
        }
        return requestId;
    }

    // The transfer timeout is a backstop behind the per-call timer above.
    QNetworkReply *reply = post(
        request,
        [this, requestId, name](int httpStatus,
                                const QByteArray &contentType,
                                const QByteArray &body) {
            m_toolCallReplies.remove(requestId);

            if (httpStatus == 0) {
                // No HTTP response at all: connection error, transfer timeout, or a
                // cancelled call (cancelToolCall() took the callback already).
                m_pending.remove(requestId);
                const ToolCallback cb = m_pendingToolCalls.take(requestId);
                if (cb) {
                    sendCancelled(requestId,
                                  QStringLiteral("connection error or timeout"));
                    cb(Tr::tr("MCP tool \"%1\" failed: the MCP server did not respond "
                              "(connection error or timeout).")
                           .arg(name),
                       false);
                }
                return;
            }

            if (httpStatus == 404) {
                // The server restarted and our session is stale - redo the
                // handshake so subsequent calls work, and ask for a retry.
                m_pending.remove(requestId);
                const ToolCallback cb = m_pendingToolCalls.take(requestId);
                if (cb) {
                    qCWarning(lmcp) << "Stale MCP session detected - re-handshaking.";
                    startHandshake();
                    cb(Tr::tr("The MCP server restarted; the call was not "
                              "executed. Please try again."),
                       false);
                }
                return;
            }

            if (httpStatus >= 400) {
                m_pending.remove(requestId);
                const ToolCallback cb = m_pendingToolCalls.take(requestId);
                if (cb)
                    cb(Tr::tr("MCP server returned HTTP %1 for tool call.").arg(httpStatus),
                       false);
                return;
            }

            const QJsonObject response = extractJsonRpcResponse(body, contentType, requestId);
            if (response.isEmpty()) {
                m_pending.remove(requestId);
                const ToolCallback cb = m_pendingToolCalls.take(requestId);
                if (cb)
                    cb(Tr::tr("MCP server returned an empty or malformed response."), false);
                return;
            }

            auto pendingIt = m_pending.find(requestId);
            if (pendingIt == m_pending.end())
                return;
            // Move the handler out of the map before erasing it: the closure is heap-allocated (too large for
            // std::function's small buffer), so destroying the map entry would free it mid-execution.
            const auto handler = std::move(pendingIt.value());
            m_pending.erase(pendingIt);
            handler(response);
        },
        // Clamped: timeoutMs may be near INT_MAX, and the sum must not overflow.
        qMin(m_config.timeoutMs, std::numeric_limits<int>::max() - 60 * 1000));
    m_toolCallReplies.insert(requestId, reply);
    return requestId;
}

void McpClient::sendRequest(
    const QString &method,
    const QJsonObject &params,
    const std::function<void(const QJsonObject &response)> &onResponse)
{
    const quint32 requestId = m_nextRequestId++;
    m_pending[requestId] = onResponse;

    const QJsonObject request = rpcRequest(requestId, method, params);
    if (m_config.isStdio()) {
        // The stdio transport has no transfer timeout: watch the request so
        // a server that never answers cannot hang the handshake forever.
        QTimer::singleShot(kRequestTimeoutMs, this, [this, requestId, method] {
            auto it = m_pending.find(requestId);
            if (it == m_pending.end())
                return; // answered in time
            const auto handler = std::move(it.value());
            m_pending.erase(it);
            // Tell the server to abandon the work, like the other timeout paths.
            sendCancelled(requestId, QStringLiteral("request timed out: ") + method);
            QJsonObject errorObj;
            errorObj.insert(QStringLiteral("message"),
                            QJsonValue(QStringLiteral("request timed out: ") + method));
            handler(QJsonObject{{QStringLiteral("error"), errorObj}});
        });
        if (!writeStdio(request)) {
            m_pending.remove(requestId);
            onResponse(QJsonObject{{"error",
                                    QJsonObject{{"message",
                                                 QStringLiteral("transport closed")}}}});
        }
        return;
    }

    post(request,
         [this, requestId](int httpStatus, const QByteArray &contentType, const QByteArray &body) {
             if (httpStatus >= 400) {
                 const auto handler = m_pending.take(requestId);
                 if (handler)
                     handler(QJsonObject{
                         {"error",
                          QJsonObject{{"message",
                                       QStringLiteral("HTTP %1").arg(httpStatus)}}}});
                 return;
             }

             const QJsonObject response = extractJsonRpcResponse(body, contentType, requestId);
             auto it = m_pending.find(requestId);
             if (it == m_pending.end())
                 return;
             // Same as in callTool: keep the handler alive in a local while
             // erasing its (heap-allocated) entry from the map.
             const auto handler = std::move(it.value());
             m_pending.erase(it);
             // An empty response indicates a malformed body.
             handler(response);
         },
         kRequestTimeoutMs);
}

void McpClient::cancelToolCall(quint32 requestId, const QString &reason)
{
    if (!m_pendingToolCalls.contains(requestId))
        return; // already finished (or never in flight): the callback ran once

    // Tell the server to abandon the work (a no-op transport-wise when the
    // connection is already gone).
    sendCancelled(requestId, reason);

    // Take the callback first: aborting the reply emits finished()
    // synchronously, and the reply handler then finds nothing to call.
    const ToolCallback cb = m_pendingToolCalls.take(requestId);
    m_pending.remove(requestId);
    const QPointer<QNetworkReply> reply = m_toolCallReplies.take(requestId);
    if (reply)
        reply->abort();
    if (cb)
        cb(reason, false);
}

void McpClient::sendCancelled(quint32 requestId, const QString &reason)
{
    QJsonObject params;
    // double(): a quint32 above INT_MAX would truncate through int().
    params[QStringLiteral("requestId")] = double(requestId);
    params[QStringLiteral("reason")] = reason;
    const QJsonObject notification = {
        {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
        {QStringLiteral("method"), QStringLiteral("notifications/cancelled")},
        {QStringLiteral("params"), params},
    };
    if (m_config.isStdio()) {
        writeStdio(notification);
        return;
    }
    // Best effort over HTTP: the aborted call's reply is gone, but this POST
    // may still reach the server.
    post(notification, [](int, const QByteArray &, const QByteArray &) {}, kRequestTimeoutMs);
}

void McpClient::sendNotification(const QString &method, const QJsonObject &params)
{
    QJsonObject message;
    message["jsonrpc"] = QStringLiteral("2.0");
    message["method"] = method;
    message["params"] = params;

    if (m_config.isStdio()) {
        writeStdio(message);
        return;
    }
    post(message, [](int, const QByteArray &, const QByteArray &) {}, kRequestTimeoutMs);
}

QNetworkReply *McpClient::post(
    const QJsonObject &rpcMessage,
    const std::function<void(int, const QByteArray &, const QByteArray &)> &handler,
    int transferTimeoutMs)
{
    QNetworkRequest request(m_config.url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    // The streamable-HTTP endpoint requires both media types in Accept.
    request.setRawHeader("Accept", "application/json, text/event-stream");
    // Request-specific headers registered for the server (e.g. the
    // "Authorization: Bearer <token>" header when token auth is enabled).
    for (const QString &header : m_config.headers) {
        const int separator = header.indexOf(QLatin1Char(':'));
        if (separator <= 0)
            continue;
        request.setRawHeader(header.left(separator).trimmed().toUtf8(),
                             header.mid(separator + 1).trimmed().toUtf8());
    }
    if (!m_sessionId.isEmpty())
        request.setRawHeader("mcp-session-id", m_sessionId.toUtf8());
    // Without a timeout a server that accepts the connection but never
    // answers would keep the request (and the conversation) busy forever.
    request.setTransferTimeout(transferTimeoutMs);

    QNetworkReply *reply = m_network.post(request,
                                          QJsonDocument(rpcMessage).toJson(QJsonDocument::Compact));

    QPointer<QNetworkReply> guard(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, handler, guard]() {
        if (guard.isNull())
            return;

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                                   .toInt();
        const QByteArray contentType =
            reply->header(QNetworkRequest::ContentTypeHeader).toByteArray();
        const QByteArray session = reply->rawHeader("mcp-session-id");
        if (!session.isEmpty())
            m_sessionId = QString::fromUtf8(session);

        const QByteArray body = reply->readAll();
        handler(status, contentType, body);
        reply->deleteLater();
    });
    return reply;
}

void McpClient::startStdioProcess()
{
    const QString cwd = m_config.cwd.trimmed().isEmpty()
                            ? toolsWorkingDirectory().toUserOutput()
                            : cleanedPath(expandHome(m_config.cwd.trimmed()));
    if (!QFileInfo(cwd).isDir()) {
        // QProcess would only report a generic FailedToStart for this.
        fail(Tr::tr("The MCP server's working directory does not exist: %1").arg(cwd),
             /*retry=*/false);
        return;
    }

    // Defensive: a leftover child would leak and keep running; killed quietly
    // since we are about to replace it.
    killStdioProcess(/*quiet=*/true);

    const bool sandboxed = mcpServerSandboxRequested(m_config);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (auto it = m_config.env.constBegin(); it != m_config.env.constEnd(); ++it)
        env.insert(it.key(), it.value());
    if (sandboxed)
        // The same policy as sandboxed bash, applied *after* the config's env
        // so a server config cannot re-add what the sandbox strips.
        env = withoutSecretVariables(env);

    QString program = m_config.command;
    QStringList arguments = m_config.args;
    if (sandboxed) {
        const McpSandboxSpec spec = mcpSandboxSpec(m_config, cwd, env);
        if (!spec.error.isEmpty()) {
            // Never silently run unsandboxed; retrying would not help until
            // the sandbox runtime is installed or the setting changed.
            fail(spec.error, /*retry=*/false);
            return;
        }
        program = spec.program;
        // The wrapper's arguments come first; the server command follows
        // unless the wrapper already carries it (Windows).
        arguments = spec.arguments;
        if (!spec.commandIncluded)
            arguments << m_config.command << m_config.args;
    }

    m_errTail.clear();
    m_stdioBuffer.clear();
    m_sandboxed = sandboxed;

    m_process = new QProcess(this);
    m_process->setProgram(program);
    m_process->setArguments(arguments);
    m_process->setWorkingDirectory(cwd);
    m_process->setProcessEnvironment(env);

    QProcess *const process = m_process;
    connect(process, &QProcess::started, this, [this, process] {
        if (m_process != process)
            return; // a stale start from a killed/replaced process
        sendInitialize();
    });
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
        if (m_process != process)
            return;
        m_stdioBuffer += process->readAllStandardOutput();
        int newline;
        while ((newline = m_stdioBuffer.indexOf('\n')) >= 0) {
            const QByteArray line = m_stdioBuffer.left(newline);
            m_stdioBuffer.remove(0, newline + 1);
            if (line.trimmed().isEmpty())
                continue;
            if (line.size() > kMaxStdioLine) {
                qCWarning(lmcp) << "MCP: dropping an oversized line (> " << kMaxStdioLine
                                << " bytes) from the server";
                continue;
            }
            handleStdioLine(line);
        }
        // A child that never emits a newline cannot grow the buffer without bound.
        if (m_stdioBuffer.size() > kMaxStdioLine) {
            qCWarning(lmcp) << "MCP: dropping an unterminated oversized chunk (> "
                            << kMaxStdioLine << " bytes) from the server";
            m_stdioBuffer.clear();
        }
    });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] {
        if (m_process != process)
            return;
        // Drain the pipe (an undrained stderr blocks the child) and keep a
        // bounded tail for reporting when the server dies.
        m_errTail += QString::fromUtf8(process->readAllStandardError());
        if (m_errTail.size() > kErrTailMax)
            m_errTail.remove(0, m_errTail.size() - kErrTailMax);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (m_process != process || error != QProcess::FailedToStart)
            return;
        // A command that cannot start (bad path, missing interpreter) is a
        // config problem; retrying would only spam the diagnostics.
        fail(Tr::tr("The MCP server process failed to start: %1").arg(process->errorString()),
             /*retry=*/false);
    });
    connect(process, &QProcess::finished, this, [this, process](int exitCode,
                                                                QProcess::ExitStatus) {
        if (m_process == process)
            m_process = nullptr;
        process->deleteLater();
        if (m_state != State::Disconnected && !m_quietKill) {
            fail(Tr::tr("The MCP server process exited with code %1.").arg(exitCode));
        }
    });

    m_process->start();
}

void McpClient::killStdioProcess(bool quiet)
{
    if (!m_process)
        return;
    QProcess *process = m_process;
    m_process = nullptr;
    m_quietKill = quiet;
    process->kill();
    // Wait the (short) death out: destroying the process while it is still
    // running would warn (the deleteLater() may not be processed in time).
    // On a timeout the finished handler deletes the process once it dies.
    const bool died = process->waitForFinished(500);
    m_quietKill = false;
    if (died)
        process->deleteLater();
    m_stdioBuffer.clear();
}

bool McpClient::writeStdio(const QJsonObject &message)
{
    if (!m_process || m_process->state() != QProcess::Running)
        return false;
    if (m_process->bytesToWrite() > kMaxStdioWrite) {
        qCWarning(lmcp) << "MCP: the server stopped reading its stdin; dropping the message";
        return false;
    }
    m_process->write(QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n');
    return true;
}

void McpClient::handleStdioLine(const QByteArray &line)
{
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qCWarning(lmcp) << "MCP: ignoring a malformed line from the server";
        return;
    }
    const QJsonObject msg = doc.object();

    if (msg.contains(QStringLiteral("id")) && msg.contains(QStringLiteral("method"))) {
        // A server-initiated request (sampling, elicitation, ...): the client
        // implements none of them; answer so the server does not wait.
        QJsonObject response;
        response[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
        response[QStringLiteral("id")] = msg.value(QStringLiteral("id"));
        response[QStringLiteral("error")] = QJsonObject{
            {QStringLiteral("code"), -32601},
            {QStringLiteral("message"), QStringLiteral("Method not found")},
        };
        writeStdio(response);
        return;
    }

    if (msg.contains(QStringLiteral("id"))) {
        // Our requests always carry numeric ids; a string, negative or huge id
        // cannot match one and is dropped (no truncated-cast collisions).
        const QJsonValue idValue = msg.value(QStringLiteral("id"));
        const double id = idValue.toDouble();
        if (!idValue.isDouble() || id < 1 || id > double(std::numeric_limits<quint32>::max()))
            return;
        const quint32 requestId = quint32(id);
        auto it = m_pending.find(requestId);
        if (it == m_pending.end())
            return; // a stale reply from a timed-out request
        const auto handler = std::move(it.value());
        m_pending.erase(it);
        handler(msg);
        return;
    }

    handleStdioNotification(msg.value(QStringLiteral("method")).toString(),
                            msg.value(QStringLiteral("params")).toObject());
}

void McpClient::handleStdioNotification(const QString &method, const QJsonObject &params)
{
    if (method == QLatin1String("notifications/tools/list_changed")) {
        // Safe during a pagination run: a refresh starts a new run whose
        // generation drops the in-flight pages' responses.
        if (m_state == State::Ready || m_state == State::Handshaking) {
            qCInfo(lmcp) << "MCP server reported a tool list change; re-requesting the list";
            requestToolList();
        }
        return;
    }
    if (method == QLatin1String("notifications/message")) {
        qCDebug(lmcp) << "MCP server log:"
                      << params.value(QStringLiteral("data")).toVariant().toString();
        return;
    }
    qCDebug(lmcp) << "MCP: ignoring notification" << method;
}

void McpClient::setTools(const QList<McpToolInfo> &newTools)
{
    m_tools = newTools;
    m_toolNames.clear();
    m_toolNames.reserve(m_tools.size());
    for (const McpToolInfo &info : m_tools)
        m_toolNames.insert(info.name);
    emit toolsChanged();
}

void McpClient::fail(const QString &reason, bool retry)
{
    qCWarning(lmcp) << reason;
    m_lastError = reason;
    m_state = State::Disconnected;
    m_sessionId.clear();
    killStdioProcess();
    failPending(reason);

    const bool hadTools = !m_tools.isEmpty();
    m_tools.clear();
    m_toolNames.clear();

    emit connectedChanged();
    if (hadTools)
        emit toolsChanged();

    // Permanent problems are not retried; an identical connectTo() re-handshakes.
    m_permanentFailure = !retry;
    if (retry)
        scheduleReconnect();
}

void McpClient::failPending(const QString &reason)
{
    const auto toolCallbacks = m_pendingToolCalls.values();
    m_pendingToolCalls.clear();
    m_pending.clear();
    // The calls are reported as failed below; do not leave their requests
    // running (their reply handlers find nothing to call any more).
    const auto toolCallReplies = std::exchange(m_toolCallReplies, {});
    for (const QPointer<QNetworkReply> &reply : toolCallReplies)
        if (reply)
            reply->abort();
    for (const ToolCallback &cb : toolCallbacks)
        if (cb)
            cb(reason, false);
}

void McpClient::scheduleReconnect()
{
    if (m_state != State::Disconnected || !m_config.isValid())
        return;
    if (!m_reconnectTimer.isActive()) {
        // Exponential backoff, capped: see kReconnectDelayMs.
        const int delay
            = qMin(kReconnectDelayMs * (1 << qMin(m_reconnectAttempts, 6)),
                   kMaxReconnectDelayMs);
        m_reconnectTimer.setInterval(delay);
        m_reconnectTimer.start();
    }
    ++m_reconnectAttempts;
}

QJsonObject McpClient::extractJsonRpcResponse(const QByteArray &body,
                                              const QByteArray &contentType,
                                              quint32 expectedId)
{
    // Server-sent events: one JSON-RPC message per "data: ..." line.
    if (contentType.contains("text/event-stream")) {
        QJsonObject best;
        const QList<QByteArray> lines = body.split('\n');
        for (const QByteArray &rawLine : lines) {
            QByteArray line = rawLine.trimmed();
            if (!line.startsWith("data:"))
                continue;
            line = line.mid(5).trimmed();
            if (line.isEmpty() || line == QLatin1String("[DONE]").toUtf8())
                continue;

            QJsonParseError err;
            const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
            if (err.error != QJsonParseError::NoError || !doc.isObject())
                continue;

            const QJsonObject msg = doc.object();
            if (expectedId != 0 && msg["id"].toInt() == int(expectedId))
                return msg;
            // Keep the last message carrying a result (skip pure notifications).
            if (msg.contains("result") || msg.contains("error"))
                best = msg;
        }
        return best;
    }

    // Plain JSON body.
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    return doc.object();
}

} // namespace LlamaCpp::Tools
