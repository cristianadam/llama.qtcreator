#pragma once

#include "mcpserverconfig.h"

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTimer>
#include <QUrl>

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QMultiMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>

class QProcess;

namespace LlamaCpp::Tools {

/*! Metadata of a tool served by an MCP server (from "tools/list"). */
struct McpToolInfo
{
    QString name;
    QString description;
    QJsonObject inputSchema;
};

/*! Minimal MCP client speaking streamable-HTTP or stdio (a child process
    exchanging NDJSON JSON-RPC); reconnects a dead server with backoff. */
class McpClient : public QObject
{
    Q_OBJECT
public:
    using ToolCallback = std::function<void(const QString &output, bool ok)>;

    explicit McpClient(QObject *parent = nullptr);
    ~McpClient() override;

    /*! Connects to (or reconfigures) the server; an identical config is a
        no-op, a changed one tears the connection down and re-handshakes. */
    void connectTo(const McpServerConfig &config);
    void disconnectFromServer();

    bool isConnected() const { return m_state == State::Ready; }
    const McpServerConfig &config() const { return m_config; }
    //! Display of the endpoint: the URL, or the command line (stdio).
    QString endpointDescription() const { return m_config.endpointDescription(); }
    /*! Human-readable reason of the last failure: the HTTP error (or the
        connection state) plus, for a stdio server, the child's stderr tail. */
    QString diagnostics() const;

    const QList<McpToolInfo> &tools() const { return m_tools; }
    bool isToolKnown(const QString &name) const { return m_toolNames.contains(name); }
    McpToolInfo toolInfo(const QString &name) const;

    /*! Calls the tool; \a callback is invoked exactly once. Returns the call
        id for cancelToolCall(), or 0 if \a callback was already invoked (server unavailable). */
    quint32 callTool(const QString &name, const QJsonObject &arguments, ToolCallback callback);

    /*! Aborts the in-flight tool call \a requestId (callback gets ok=false)
        and sends MCP "notifications/cancelled"; a no-op once it finished. */
    void cancelToolCall(quint32 requestId, const QString &reason);

signals:
    void connectedChanged();
    void toolsChanged();

private:
    enum class State { Disconnected, Handshaking, Ready };

    void sendRequest(
        const QString &method,
        const QJsonObject &params,
        const std::function<void(const QJsonObject &response)> &onResponse);
    void sendNotification(const QString &method, const QJsonObject &params);
    // MCP "notifications/cancelled" for an abandoned request (best effort).
    void sendCancelled(quint32 requestId, const QString &reason);
    // A \a transferTimeoutMs without any data exchanged aborts the request;
    // \a handler then sees HTTP status 0 and an empty body.
    QNetworkReply *post(const QJsonObject &rpcMessage,
                        const std::function<void(int httpStatus,
                                                 const QByteArray &contentType,
                                                 const QByteArray &body)> &handler,
                        int transferTimeoutMs);

    void startHandshake();
    void sendInitialize();
    void requestToolList(const QString &cursor = {});
    void setTools(const QList<McpToolInfo> &newTools);
    void fail(const QString &reason, bool retry = true);
    void failPending(const QString &reason);
    void scheduleReconnect();

    // stdio transport
    void startStdioProcess();
    void killStdioProcess(bool quiet = false);
    bool writeStdio(const QJsonObject &message);
    void handleStdioLine(const QByteArray &line);
    void handleStdioNotification(const QString &method, const QJsonObject &params);

    static QJsonObject extractJsonRpcResponse(const QByteArray &body,
                                              const QByteArray &contentType,
                                              quint32 expectedId);

    State m_state = State::Disconnected;
    McpServerConfig m_config;
    QList<McpToolInfo> m_tools;
    QSet<QString> m_toolNames;
    quint32 m_nextRequestId = 1;
    QMap<quint32, std::function<void(const QJsonObject &)>> m_pending;
    // Tool calls in flight (kept so they can be failed on disconnect)
    QMultiMap<quint32, ToolCallback> m_pendingToolCalls;
    QString m_lastError;
    // Set once tools/list returned an empty list (a retry is in flight or
    // done); reset on each handshake.
    bool m_toolListRetried = false;

    // HTTP transport
    QNetworkAccessManager m_network;
    QString m_sessionId;
    // The replies of the tool calls in flight (so cancelToolCall() can abort
    // them)
    QHash<quint32, QPointer<QNetworkReply>> m_toolCallReplies;
    // Tools accumulated across the pages of a paginated tools/list
    QList<McpToolInfo> m_toolListPage;
    // Pages fetched in the current tools/list pagination run (bounded).
    int m_toolListPages = 0;

    // stdio transport
    QProcess *m_process = nullptr;
    QByteArray m_stdioBuffer; // partial NDJSON lines read so far (bytes: the
                              // buffer must not split UTF-8 sequences)
    QString m_errTail; // bounded tail of the child's stderr, for diagnostics
    QTimer m_reconnectTimer;
    // Consecutive reconnect failures (the backoff's exponent); reset on a
    // successful handshake or a config change.
    int m_reconnectAttempts = 0;
    // Set when fail() declined to schedule a reconnect (a permanent problem);
    // an identical connectTo() re-handshakes from this state.
    bool m_permanentFailure = false;
    // Set while killStdioProcess() waits for the child's death, so the
    // finished handler does not report a deliberate kill as a failure.
    bool m_quietKill = false;
    // Set while the child runs sandboxed (for the diagnostics hint).
    bool m_sandboxed = false;
    // Bumped on every fresh tools/list run; a page response from an older
    // run is dropped (a refresh may restart pagination mid-flight).
    int m_toolListGeneration = 0;
};

} // namespace LlamaCpp::Tools

#ifdef WITH_TESTS
namespace LlamaCpp {
namespace Internal {
// Test object for the "Qt Creator -test llamacpp" run; see
// tools/mcpclient_test.cpp.
QObject *createMcpClientTest();
} // namespace Internal
} // namespace LlamaCpp
#endif // WITH_TESTS
