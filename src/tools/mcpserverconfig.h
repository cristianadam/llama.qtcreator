#pragma once

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVector>

#include <limits>
#include <optional>

namespace LlamaCpp::Tools {

/*! A user-configured MCP server (streamable-HTTP or stdio), persisted as a
    JSON array in the McpServers setting; the Cursor format imports read-only. */
struct McpServerConfig
{
    //! The default per-tool-call timeout; not stored when unchanged.
    static constexpr int kDefaultTimeoutMs = 600000;

    QString name; //!< display name (also the tool group name in the chat)

    //! streamable-HTTP endpoint; empty for a stdio server
    QUrl url;
    QStringList headers; //!< raw "Name: value" request headers (HTTP only)

    //! stdio transport: the child process to spawn (empty for an HTTP server)
    QString command;
    QStringList args;
    QMap<QString, QString> env; //!< merged over the parent environment
    QString cwd; //!< empty: the tools' working directory

    //! Per-tool-call timeout in milliseconds (both transports).
    int timeoutMs = kDefaultTimeoutMs;

    //! Per-server sandbox override for stdio servers; \c std::nullopt follows
    //! the global "Sandbox commands" setting.
    std::optional<bool> sandbox;

    bool isStdio() const { return !command.trimmed().isEmpty(); }

    bool isValid() const
    {
        if (name.trimmed().isEmpty())
            return false;
        if (isStdio())
            return true; // isStdio() already checked the command
        return url.isValid()
               && (url.scheme() == QLatin1String("http")
                   || url.scheme() == QLatin1String("https"));
    }

    //! Human-readable endpoint for display: the URL, or the command line.
    QString endpointDescription() const
    {
        if (isStdio()) {
            QString line = command;
            for (const QString &arg : args)
                line += QLatin1Char(' ') + arg;
            return line;
        }
        return url.toString();
    }

    bool operator==(const McpServerConfig &other) const
    {
        return name == other.name
               && url == other.url
               && headers == other.headers
               && command == other.command
               && args == other.args
               && env == other.env
               && cwd == other.cwd
               && timeoutMs == other.timeoutMs
               && sandbox == other.sandbox;
    }

    /*! Parses the stored JSON (array or Cursor "mcpServers" format); invalid
        or duplicate-name entries are skipped (first wins). */
    static QVector<McpServerConfig> fromJson(const QString &json)
    {
        QVector<McpServerConfig> servers;
        if (json.trimmed().isEmpty())
            return servers;

        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
        if (err.error != QJsonParseError::NoError || doc.isNull())
            return servers;

        QSet<QString> seenNames;
        auto append = [&servers, &seenNames](const McpServerConfig &config) {
            if (config.isValid() && !seenNames.contains(config.name)) {
                seenNames.insert(config.name);
                servers.append(config);
            }
        };

        if (doc.isArray()) {
            for (const QJsonValue &v : doc.array())
                append(fromJsonObject(v.toObject()));
        } else if (doc.isObject()) {
            // Cursor/Claude format: {"mcpServers": {name: {...}}}
            const QJsonObject serversObj = doc.object().value(QStringLiteral("mcpServers")).toObject();
            for (auto it = serversObj.constBegin(); it != serversObj.constEnd(); ++it) {
                McpServerConfig config = fromJsonObject(it.value().toObject());
                if (config.name.isEmpty())
                    config.name = it.key();
                append(config);
            }
        }
        return servers;
    }

    static QString toJson(const QVector<McpServerConfig> &servers)
    {
        QJsonArray array;
        for (const McpServerConfig &server : servers) {
            QJsonObject o = toJsonObject(server);
            array.append(o);
        }
        return QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact));
    }

private:
    static McpServerConfig fromJsonObject(const QJsonObject &o)
    {
        McpServerConfig config;
        config.name = o.value(QStringLiteral("name")).toString().trimmed();
        config.url = QUrl(o.value(QStringLiteral("url")).toString().trimmed());
        // The array format is a list of raw "Name: value" strings; Cursor
        // spells headers as an object ({"Name": "value"}).
        const QJsonValue headersValue = o.value(QStringLiteral("headers"));
        if (headersValue.isArray()) {
            for (const QJsonValue &h : headersValue.toArray()) {
                const QString header = h.toString().trimmed();
                if (!header.isEmpty())
                    config.headers << header;
            }
        } else if (headersValue.isObject()) {
            const QJsonObject headersObj = headersValue.toObject();
            for (auto it = headersObj.constBegin(); it != headersObj.constEnd(); ++it) {
                const QString value = it.value().toString().trimmed();
                if (!it.key().isEmpty() && !value.isEmpty())
                    config.headers << it.key() + QStringLiteral(": ") + value;
            }
        }
        config.command = o.value(QStringLiteral("command")).toString().trimmed();
        // Args are positional: an empty-string argument is significant and
        // must not be dropped.
        for (const QJsonValue &a : o.value(QStringLiteral("args")).toArray())
            config.args << a.toString();
        const QJsonObject envObj = o.value(QStringLiteral("env")).toObject();
        for (auto it = envObj.constBegin(); it != envObj.constEnd(); ++it)
            config.env.insert(it.key(), it.value().toString());
        config.cwd = o.value(QStringLiteral("cwd")).toString().trimmed();
        // llama.cpp's config spells the timeout "timeout_ms", the stored
        // array format "timeoutMs"; accept both.
        const QJsonValue timeout
            = o.contains(QStringLiteral("timeoutMs")) ? o.value(QStringLiteral("timeoutMs"))
                                                      : o.value(QStringLiteral("timeout_ms"));
        if (timeout.isDouble() && timeout.toDouble() > 0
            && timeout.toDouble() <= double(std::numeric_limits<int>::max()))
            config.timeoutMs = int(timeout.toDouble());
        const QJsonValue sandbox = o.value(QStringLiteral("sandbox"));
        if (sandbox.isBool())
            config.sandbox = sandbox.toBool();
        return config;
    }

    static QJsonObject toJsonObject(const McpServerConfig &server)
    {
        QJsonObject o;
        o[QStringLiteral("name")] = server.name;
        if (!server.isStdio()) {
            o[QStringLiteral("url")] = server.url.toString();
            QJsonArray headers;
            for (const QString &header : server.headers)
                headers.append(header);
            o[QStringLiteral("headers")] = headers;
        } else {
            o[QStringLiteral("command")] = server.command;
            QJsonArray args;
            for (const QString &arg : server.args)
                args.append(arg);
            o[QStringLiteral("args")] = args;
            QJsonObject env;
            for (auto it = server.env.constBegin(); it != server.env.constEnd(); ++it)
                env[it.key()] = it.value();
            o[QStringLiteral("env")] = env;
            if (!server.cwd.isEmpty())
                o[QStringLiteral("cwd")] = server.cwd;
            if (server.sandbox.has_value())
                o[QStringLiteral("sandbox")] = *server.sandbox;
        }
        // The per-call timeout applies to both transports; the default is
        // not stored.
        if (server.timeoutMs != kDefaultTimeoutMs)
            o[QStringLiteral("timeoutMs")] = server.timeoutMs;
        return o;
    }
};

} // namespace LlamaCpp::Tools
