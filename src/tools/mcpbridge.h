#pragma once

#include <QObject>

#include "factory.h"
#include "mcpclient.h"
#include "tool.h"

#include <QPair>
#include <QPointer>
#include <QUrl>
#include <QVector>
#include <memory>

namespace LlamaCpp {

/*! Publishes the tools of the Qt Creator MCP server and the configured
    servers as a remote tool provider; tool names are unique (the first server wins on a clash). */
class McpBridge : public QObject, public RemoteToolProvider
{
    Q_OBJECT
public:
    //! Connection state of one server, for display on the settings page.
    struct ServerStatus
    {
        QString name;
        QUrl url;
        bool connected = false;
        //! Human-readable reason of the last failure (empty when healthy).
        QString diagnostics;
    };

    static McpBridge &instance();

    //! Display name of the builtin Qt Creator MCP server (its tool group
    //! name); reserved - configured servers must not use it.
    static QString builtInServerName();

    /*! Starts watching for the builtin Qt Creator MCP server and connects
        the configured servers. Safe to call multiple times. */
    void start();

    // RemoteToolProvider
    QStringList toolNames() const override;
    std::unique_ptr<Tool> createTool(const QString &name) const override;

    bool isMcpTool(const QString &name) const;
    //! Display name of the server that serves the tool, empty if none.
    QString serverForTool(const QString &name) const;
    Tools::McpToolInfo toolInfo(const QString &name) const;

    //! Identifies an in-flight tool call, for cancelToolCall().
    struct ToolCallHandle
    {
        QPointer<Tools::McpClient> client; // null once the client is gone
        quint32 requestId = 0;             // 0: no call in flight
    };

    /*! Forwards a tool call to the server that serves it. The returned
        handle is empty when \a callback was already invoked synchronously
        (no server serves the tool, or it is unavailable). */
    ToolCallHandle callTool(const QString &name,
                            const QJsonObject &arguments,
                            std::function<void(const QString &output, bool ok)> callback);

    /*! Aborts the call identified by \a handle; its callback is invoked
        with \a reason and ok=false unless it already finished. */
    static void cancelToolCall(const ToolCallHandle &handle, const QString &reason);

    /*! All servers (builtin first, then the configured ones in stored
        order) with their current connection state. */
    QList<ServerStatus> serverStatuses() const;

signals:
    void toolsChanged();
    void connectionChanged();

private:
    struct Server
    {
        QString name;
        Tools::McpClient *client = nullptr;
    };

    explicit McpBridge();

    const Server *findServerForTool(const QString &name) const;
    void syncServers();
    void onBuiltInServersChanged();
    QPair<QUrl, QStringList> builtInServerConnection() const;

    QVector<Server> m_servers; // builtin server first, then the configured ones
    QUrl m_builtInUrl;
    QStringList m_builtInHeaders;
    bool m_builtInActive = false;
    bool m_started = false;
};

} // namespace LlamaCpp
