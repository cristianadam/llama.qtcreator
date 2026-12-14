#pragma once

#include <QSqlDatabase>
#include <QStringList>
#include <QVariant>
#include <QVector>

#include "memindex.h"

namespace LlamaCpp {

struct Conversation;
struct Message;

class Storage : public QObject
{
    Q_OBJECT
public:
    Storage();
    static Storage &instance(); // singleton

    //! The FTS5 index over past messages (memory search); isAvailable() is
    //! false when the Qt build's SQLite lacks FTS5.
    MemoryIndex &memoryIndex() { return m_memory; }
    bool memoryIndexAvailable() const { return m_memory.isAvailable(); }

    QList<Conversation> getAllConversations();
    Conversation getOneConversation(const QString &convId);
    //! \a workdir is the working directory the conversation happens in; it
    //! scopes it for the memory_search tool.
    Conversation createConversation(const QString &name, const QString &parentId = {},
                                    const QString &workdir = {});
    void renameConversation(const QString &convId, const QString &name);
    void deleteConversation(const QString &convId);

    QVector<Message> getMessages(const QString &convId);
    void appendMsg(Message &msg, qint64 parentNodeId);
    //! The messages of the parent chain ending at \a leafNodeId, oldest first.
    static QVector<Message> filterByLeafNodeId(const QVector<Message> &msgs,
                                               qint64 leafNodeId,
                                               bool includeRoot);
    bool updateMessageExtra(const LlamaCpp::Message &msg, const QList<QVariantMap> &extra);
    bool updateMessageContent(const Message &msg);
    bool deleteMessageBranch(qint64 msgId);
    //! Points the conversation's currNode at \a nodeId (deleteMessageBranch
    //! does not touch it, so a deleted current branch would otherwise leave
    //! a ghost node behind).
    void setCurrentNode(const QString &convId, qint64 nodeId);

    // Chat input history, most recent first (for the input's Up/Down
    // navigation). Stored here rather than in QtCreator.ini: entries can be
    // multiline, which does not fit an INI key well.
    QStringList inputHistory();
    void addInputHistory(const QString &text);
    void clearInputHistory();

signals:
    void conversationCreated(const QString &convId);
    void conversationRenamed(const QString &convId);
    void conversationDeleted(const QString &convId);
    void messageAppended(const LlamaCpp::Message &msg, qint64 pendingId);
    void messageExtraUpdated(const LlamaCpp::Message &msg, const QList<QVariantMap> &newExtra);
    void messageContentUpdated(const LlamaCpp::Message &msg);

private:
    //! One-time (idempotent) move of the legacy inline thinking sections into
    //! the reasoning column; a no-op once none are left.
    void migrateInlineThinking();

    QSqlDatabase db;
    MemoryIndex m_memory;
};

} // namespace LlamaCpp
