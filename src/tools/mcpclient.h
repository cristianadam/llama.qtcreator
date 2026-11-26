#pragma once

#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTimer>
#include <QUrl>

#include <QHash>
#include <QList>
#include <QMap>
#include <QMultiMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>

namespace LlamaCpp::Tools {

/*! Metadata of a tool served by an MCP server (from "tools/list"). */
struct McpToolInfo
{
    QString name;
    QString description;
    QJsonObject inputSchema;
};

/*! Minimal MCP streamable-HTTP client (enough to discover and invoke tools);
    handles plain JSON and SSE response bodies. All methods run on the main thread. */
class McpClient : public QObject
{
    Q_OBJECT
public:
    using ToolCallback = std::function<void(const QString &output, bool ok)>;

    explicit McpClient(QObject *parent = nullptr);
    ~McpClient() override;

    /*! Connects to the server endpoint; \a httpHeaders are raw "Name: value"
        request headers sent with every request (e.g. Authorization). */
    void connectTo(const QUrl &url, const QStringList &httpHeaders = {});
    void disconnectFromServer();

    bool isConnected() const { return m_state == State::Ready; }
    const QUrl &url() const { return m_url; }

    const QList<McpToolInfo> &tools() const { return m_tools; }
    bool isToolKnown(const QString &name) const { return m_toolNames.contains(name); }
    McpToolInfo toolInfo(const QString &name) const;

    /*! Calls the tool; \a callback is invoked exactly once. Returns the call
        id for cancelToolCall(), or 0 if \a callback was already invoked (server unavailable). */
    quint32 callTool(const QString &name, const QJsonObject &arguments, ToolCallback callback);

    /*! Aborts the in-flight tool call \a requestId and invokes its callback
        with \a reason and ok=false. A no-op when the call already finished
        (its callback is never invoked twice). */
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
    // A \a transferTimeoutMs without any data exchanged aborts the request;
    // \a handler then sees HTTP status 0 and an empty body.
    QNetworkReply *post(const QJsonObject &rpcMessage,
                        const std::function<void(int httpStatus,
                                                 const QByteArray &contentType,
                                                 const QByteArray &body)> &handler,
                        int transferTimeoutMs);

    void startHandshake();
    void requestToolList();
    void setTools(const QList<McpToolInfo> &newTools);
    void fail(const QString &reason);
    void failPending(const QString &reason);

    static QJsonObject extractJsonRpcResponse(const QByteArray &body,
                                              const QByteArray &contentType,
                                              quint32 expectedId);

    State m_state = State::Disconnected;
    QUrl m_url;
    QStringList m_requestHeaders; // raw "Name: value" strings
    QString m_sessionId;
    QNetworkAccessManager m_network;
    QList<McpToolInfo> m_tools;
    QSet<QString> m_toolNames;
    quint32 m_nextRequestId = 1;
    QMap<quint32, std::function<void(const QJsonObject &)>> m_pending;
    // Tool calls in flight (kept so they can be failed on disconnect)
    QMultiMap<quint32, ToolCallback> m_pendingToolCalls;
    // Their network replies (so cancelToolCall() can abort them)
    QHash<quint32, QPointer<QNetworkReply>> m_toolCallReplies;
    // Set once tools/list returned an empty list (a retry is in flight or
    // done); reset on each handshake.
    bool m_toolListRetried = false;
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
