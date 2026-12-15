#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>

#include <atomic>

#include <coreplugin/icore.h>

#include "llamastorage.h"
#include "llamatypes.h"
#include "llamathinkingsectionparser.h"

Q_LOGGING_CATEGORY(llamaStorage, "llama.cpp.storage", QtWarningMsg)

namespace LlamaCpp {

static constexpr int kMaxInputHistoryEntries = 100;

static QString serialize(const QList<QVariantMap> &list)
{
    QJsonArray arr;
    for (const QVariantMap &m : list)
        arr.append(QJsonObject::fromVariantMap(m));
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

static QList<QVariantMap> deserializeExtra(const QString &json)
{
    QList<QVariantMap> list;
    QJsonDocument d = QJsonDocument::fromJson(json.toUtf8());
    if (!d.isArray())
        return list;
    for (const QJsonValue &v : d.array()) {
        if (v.isObject())
            list.append(v.toObject().toVariantMap());
    }
    return list;
}

static QString serialize(const TimingReport &tr)
{
    QJsonObject obj;
    obj["cache_n"] = tr.cache_n;
    obj["prompt_n"] = tr.prompt_n;
    obj["prompt_ms"] = tr.prompt_ms;
    obj["predicted_n"] = tr.predicted_n;
    obj["predicted_ms"] = tr.predicted_ms;
    obj["turn_ms"] = tr.turn_ms;

    QJsonDocument doc(obj);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

static TimingReport deserializeTimingsReport(const QString &json)
{
    TimingReport result;

    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isObject())
        return result;

    QJsonObject obj = doc.object();
    auto getDouble = [&](const QString &key, double &field) {
        if (obj.contains(key))
            field = obj[key].toDouble();
    };

    getDouble("cache_n", result.cache_n);
    getDouble("prompt_n", result.prompt_n);
    getDouble("prompt_ms", result.prompt_ms);
    getDouble("predicted_n", result.predicted_n);
    getDouble("predicted_ms", result.predicted_ms);
    if (obj.contains("turn_ms"))
        result.turn_ms = obj["turn_ms"].toInteger();

    return result;
}

Storage &Storage::instance()
{
    static Storage inst;
    return inst;
}

Storage::Storage()
    : m_memory(db)
{
    // Test hook: point the singleton at a scratch database (the file's
    // directory must already exist).
    QString databasePath;
#ifdef WITH_TESTS
    const QString testDb = qEnvironmentVariable("LLAMA_CPP_TEST_DB");
    if (!testDb.isEmpty())
        databasePath = testDb;
#endif
    if (databasePath.isEmpty()) {
        const Utils::FilePath cacheResourceDir = Core::ICore::cacheResourcePath(".");
        cacheResourceDir.ensureWritableDir();
        databasePath = Core::ICore::cacheResourcePath("llamacpp.db").path();
    }
    qCDebug(llamaStorage) << "Storage path:" << databasePath;
    db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(databasePath);
    if (!db.open()) {
        qFatal("Failed to open database: %s", qPrintable(db.lastError().text()));
    }
    // create tables if not exist
    QSqlQuery q(db);
    if (!q.exec("CREATE TABLE IF NOT EXISTS conversations "
                "(id TEXT PRIMARY KEY, lastModified INTEGER, currNode INTEGER, name TEXT, "
                "parent TEXT, workdir TEXT)"))
        qCCritical(llamaStorage) << "Failed to create table \"conversations\"" << q.lastError();

    // Migrate older databases that lack the parent or workdir column (task
    // conversations nest under their spawner; workdir scopes memory_search);
    // check the schema via PRAGMA, not the contents.
    QSet<QString> conversationColumns;
    if (q.exec("PRAGMA table_info(conversations)")) {
        while (q.next())
            conversationColumns.insert(q.value(1).toString());
    }
    if (!conversationColumns.contains("parent")) {
        if (q.exec("ALTER TABLE conversations ADD COLUMN parent TEXT"))
            qCDebug(llamaStorage) << "Added \"parent\" column to conversations table";
        else
            qCWarning(llamaStorage) << "Failed to add \"parent\" column" << q.lastError();
    }
    if (!conversationColumns.contains("workdir")) {
        if (q.exec("ALTER TABLE conversations ADD COLUMN workdir TEXT"))
            qCDebug(llamaStorage) << "Added \"workdir\" column to conversations table";
        else
            qCWarning(llamaStorage) << "Failed to add \"workdir\" column" << q.lastError();
    }

    if (!q.exec("CREATE TABLE IF NOT EXISTS messages "
                "(id INTEGER PRIMARY KEY AUTOINCREMENT, convId TEXT, type TEXT, timestamp INTEGER, "
                "role TEXT, "
                "content TEXT, "
                "timings TEXT, "
                "extra TEXT, "
                "parent INTEGER, "
                "children TEXT, "
                "FOREIGN KEY(convId) REFERENCES conversations(id))"))
        qCCritical(llamaStorage) << "Failed to create table \"messages\"" << q.lastError();

    // Add the reasoning column to older databases (the thinking is stored
    // separately from the reply, like the web UI); check via PRAGMA.
    QSet<QString> messageColumns;
    if (q.exec("PRAGMA table_info(messages)")) {
        while (q.next())
            messageColumns.insert(q.value(1).toString());
    }
    bool hasReasoningColumn = messageColumns.contains("reasoning");
    if (!hasReasoningColumn) {
        hasReasoningColumn
            = q.exec("ALTER TABLE messages ADD COLUMN reasoning TEXT");
        if (hasReasoningColumn)
            qCDebug(llamaStorage) << "Added \"reasoning\" column to messages table";
        else
            qCWarning(llamaStorage) << "Failed to add \"reasoning\" column" << q.lastError();
    }
    // Data-driven and idempotent (like the memory index): a no-op once no inline
    // thinking is left, so it also heals an interrupted earlier migration.
    if (hasReasoningColumn)
        migrateInlineThinking();

    // create indexes for quick lookups
    if (!q.exec("CREATE INDEX IF NOT EXISTS idx_messages_convId ON messages(convId)"))
        qCCritical(llamaStorage) << "Failed to create table \"idx_messages_convId\""
                                 << q.lastError();

    if (!q.exec("CREATE TABLE IF NOT EXISTS input_history "
                "(id INTEGER PRIMARY KEY AUTOINCREMENT, text TEXT)"))
        qCCritical(llamaStorage) << "Failed to create table \"input_history\"" << q.lastError();

    // The memory-search index over past messages (no-op when FTS5 is missing).
    m_memory.init();
}

void Storage::migrateInlineThinking()
{
    // The memory index is not re-synced: it was built with the thinking
    // sections already stripped, so it matches the migrated content.
    QSqlQuery q(db);
    q.prepare("SELECT id, content FROM messages "
              "WHERE role = 'assistant' AND content LIKE ?");
    // LIKE is case-insensitive; the case-sensitive parse skips false hits.
    QString likePattern = ThinkingSectionParser::legacyThinkingStartToken();
    likePattern.prepend(QLatin1Char('%'));
    likePattern.append(QLatin1Char('%'));
    q.addBindValue(likePattern);
    if (!q.exec()) {
        qCWarning(llamaStorage) << "migrateInlineThinking: select failed" << q.lastError();
        return;
    }

    struct Row
    {
        qint64 id;
        QString reasoning;
        QString visible;
    };
    QVector<Row> rows;
    while (q.next()) {
        const QString content = q.value(1).toString();
        const auto split = ThinkingSectionParser::splitLegacyThinkingSections(content);
        if (split.reasoning.isEmpty())
            continue; // nothing to move (e.g. a stray tag only)
        rows.append({q.value(0).toLongLong(), split.reasoning, split.visible});
    }
    if (rows.isEmpty())
        return;

    if (!db.transaction()) {
        qCWarning(llamaStorage)
            << "migrateInlineThinking: cannot start transaction" << db.lastError();
        return;
    }
    q.prepare("UPDATE messages SET content = :content, reasoning = :reasoning WHERE id = :id");
    bool ok = true;
    for (const Row &row : std::as_const(rows)) {
        q.bindValue(":content", row.visible);
        q.bindValue(":reasoning", row.reasoning);
        q.bindValue(":id", row.id);
        if (!q.exec()) {
            qCWarning(llamaStorage)
                << "migrateInlineThinking: update failed for" << row.id << q.lastError();
            ok = false;
            break;
        }
    }
    if (ok) {
        db.commit();
        qCInfo(llamaStorage) << "migrateInlineThinking: moved the inline thinking of"
                             << rows.size() << "messages into the reasoning column";
    } else {
        db.rollback();
    }
}

QList<Conversation> Storage::getAllConversations()
{
    QVector<Conversation> res;
    QSqlQuery q(db);
    q.prepare("SELECT * FROM conversations ORDER BY lastModified DESC");
    if (!q.exec())
        qCWarning(llamaStorage) << "getAllConversations" << q.lastError();

    while (q.next()) {
        Conversation c;
        c.id = q.value("id").toString();
        c.lastModified = q.value("lastModified").toLongLong();
        c.currNode = q.value("currNode").toLongLong();
        c.name = q.value("name").toString();
        c.parentId = q.value("parent").toString();
        c.workdir = q.value("workdir").toString();
        res.append(c);
    }
    return res;
}

Conversation Storage::getOneConversation(const QString &convId)
{
    QSqlQuery q(db);
    q.prepare("SELECT * FROM conversations WHERE  id = (:id)");
    q.bindValue(":id", convId);
    if (!q.exec()) {
        qCWarning(llamaStorage) << "getOneConversation" << convId << q.lastError();
        return {};
    }
    if (!q.next())
        return {};

    Conversation c;
    c.id = q.value("id").toString();
    c.lastModified = q.value("lastModified").toLongLong();
    c.currNode = q.value("currNode").toLongLong();
    c.name = q.value("name").toString();
    c.parentId = q.value("parent").toString();
    c.workdir = q.value("workdir").toString();
    return c;
}

Conversation Storage::createConversation(const QString &name, const QString &parentId,
                                         const QString &workdir)
{
    qint64 now = QDateTime::currentMSecsSinceEpoch() - 1;

    // The timestamp alone collides within the same millisecond (the task tool
    // spawns several in a row); a process-local counter keeps ids unique.
    static std::atomic<qulonglong> convSeq{0};

    QSqlQuery q(db);
    q.prepare("INSERT INTO conversations (id,lastModified,currNode,name,parent,workdir) "
              "VALUES (:id,:lm,:curr,:name,:parent,:workdir)");
    QString convId = QStringLiteral("conv-%1-%2").arg(now).arg(++convSeq, 0);
    q.bindValue(":id", convId);
    q.bindValue(":lm", now);
    q.bindValue(":curr", -1); // Will be updated after root message is created
    q.bindValue(":name", name);
    q.bindValue(":parent", parentId);
    q.bindValue(":workdir", workdir);
    if (!q.exec())
        qCWarning(llamaStorage) << "createConversation insert into conversations" << q.lastError();

    // create root node
    q.prepare("INSERT INTO messages "
              "(convId,type,timestamp,role,content,timings,extra,parent,children) "
              "VALUES (:conv,:type,:ts,:role,:content,:timings,:extra,:parent,:children)");
    q.bindValue(":conv", convId);
    q.bindValue(":type", "root");
    q.bindValue(":ts", now);
    q.bindValue(":role", "system");
    q.bindValue(":content", "");
    q.bindValue(":timings", "");
    q.bindValue(":extra", "[]");
    q.bindValue(":parent", -1);
    q.bindValue(":children", "[]");
    if (!q.exec())
        qCWarning(llamaStorage) << "createConversation insert into messages" << q.lastError();

    // Get the auto-generated root message ID
    qint64 rootMsgId = q.lastInsertId().toLongLong();

    // Update conversation with actual root message ID
    q.prepare("UPDATE conversations SET currNode = (:curr) WHERE id = (:id)");
    q.bindValue(":curr", rootMsgId);
    q.bindValue(":id", convId);
    if (!q.exec())
        qCWarning(llamaStorage) << "createConversation update currNode" << q.lastError();

    Conversation c;
    c.id = convId;
    c.lastModified = now;
    c.currNode = rootMsgId;
    c.name = name;
    c.parentId = parentId;
    c.workdir = workdir;

    emit conversationCreated(convId);

    return c;
}

void Storage::renameConversation(const QString &convId, const QString &name)
{
    QSqlQuery q(db);
    q.prepare("UPDATE conversations SET name = (:name), lastModified = (:lm) WHERE id = (:id)");
    q.bindValue(":name", name);
    q.bindValue(":lm", QDateTime::currentMSecsSinceEpoch());
    q.bindValue(":id", convId);
    if (!q.exec())
        qCWarning(llamaStorage) << "updateConversationName" << q.lastError();

    emit conversationRenamed(convId);
}

void Storage::deleteConversation(const QString &convId)
{
    QSqlQuery q(db);

    // Re-parent any task conversations nested under this one so they surface
    // at the top level instead of being left orphaned.
    q.prepare("UPDATE conversations SET parent = '' WHERE parent = (:id)");
    q.bindValue(":id", convId);
    if (!q.exec())
        qCWarning(llamaStorage) << "Re-parenting children of conversation" << convId << q.lastError();

    q.prepare("DELETE FROM conversations WHERE id = (:id)");
    q.bindValue(":id", convId);
    if (!q.exec())
        qCWarning(llamaStorage) << "removeConversation from conversations" << q.lastError();

    q.prepare("DELETE FROM messages WHERE convId = (:id)");
    q.bindValue(":id", convId);
    if (!q.exec())
        qCWarning(llamaStorage) << "removeConversation from messages" << q.lastError();

    m_memory.removeConversation(convId);

    emit conversationDeleted(convId);
}

QVector<Message> Storage::getMessages(const QString &convId)
{
    QVector<Message> res;
    QSqlQuery q(db);
    q.prepare("SELECT * FROM messages WHERE convId = (:id) ORDER BY timestamp ASC");
    q.bindValue(":id", convId);
    if (!q.exec()) {
        qCWarning(llamaStorage) << "getMessages select from message" << convId << q.lastError();
        return res;
    }
    while (q.next()) {
        Message m;
        m.id = q.value("id").toLongLong();
        m.convId = q.value("convId").toString();
        m.type = q.value("type").toString();
        m.timestamp = q.value("timestamp").toLongLong();
        m.role = q.value("role").toString();
        m.content = q.value("content").toString();
        m.reasoning = q.value("reasoning").toString();
        m.timings = deserializeTimingsReport(q.value("timings").toString());
        m.extra = deserializeExtra(q.value("extra").toString());
        m.parent = q.value("parent").toLongLong();
        QJsonArray arr = QJsonDocument::fromJson(q.value("children").toString().toUtf8()).array();
        for (const QJsonValue &v : std::as_const(arr))
            m.children.append(v.toInteger());
        res.append(m);
    }
    return res;
}

void Storage::appendMsg(Message &msg, qint64 parentNodeId)
{
    QSqlQuery q(db);
    db.transaction();

    // Check if the parent node actually exists.
    // If not, the conversation's currNode is likely a "ghost" from a deleted branch.
    QSqlQuery qCheck(db);
    qCheck.prepare("SELECT id FROM messages WHERE id = :pid");
    qCheck.bindValue(":pid", parentNodeId);

    if (!qCheck.exec() || !qCheck.next()) {
        qCWarning(llamaStorage) << "appendMsg: parent node" << parentNodeId
                                << "not found. Recovering by attaching to conversation root.";

        // Try to find the root message for this conversation to re-anchor the thread
        QSqlQuery qRoot(db);
        qRoot.prepare("SELECT id FROM messages WHERE convId = :conv AND type = 'root'");
        qRoot.bindValue(":conv", msg.convId);

        if (qRoot.exec() && qRoot.next()) {
            parentNodeId = qRoot.value(0).toLongLong();
        } else {
            qCWarning(llamaStorage)
                << "appendMsg: Failed to find root for conversation" << msg.convId << ". Aborting.";
            db.rollback();
            return;
        }
    }

    // Insert new message using the (potentially updated) parentNodeId
    q.prepare("INSERT INTO messages "
              "(convId,type,timestamp,role,content,reasoning,timings,extra,parent,children) "
              "VALUES (:conv,:type,:ts,:role,:content,:reasoning,:timings,:extra,:parent,:children)");
    q.bindValue(":conv", msg.convId);
    q.bindValue(":type", msg.type);
    q.bindValue(":ts", msg.timestamp);
    q.bindValue(":role", msg.role);
    q.bindValue(":content", msg.content);
    q.bindValue(":reasoning", msg.reasoning);
    q.bindValue(":timings", serialize(msg.timings));
    q.bindValue(":extra", serialize(msg.extra));
    q.bindValue(":parent", parentNodeId);
    q.bindValue(":children", "[]");

    if (!q.exec()) {
        qCWarning(llamaStorage) << "appendMsg: Failed to insert messages" << parentNodeId
                                << q.lastError();
        db.rollback();
        return;
    }

    // Get the auto-generated ID
    qint64 pendingId = msg.role == "assistant" ? msg.id : -1;
    msg.id = q.lastInsertId().toLongLong();

    // Update parent's children list
    q.prepare("SELECT children FROM messages WHERE id = :pid");
    q.bindValue(":pid", parentNodeId);
    if (!q.exec() || !q.next()) {
        qCWarning(llamaStorage) << "appendMsg: Failed to select children for parent node"
                                << parentNodeId << q.lastError();
        db.rollback();
        return;
    }

    QJsonArray arr = QJsonDocument::fromJson(q.value(0).toString().toUtf8()).array();
    arr.append(msg.id);
    q.prepare("UPDATE messages SET children = (:arr) WHERE id = (:pid)");
    q.bindValue(":arr", QJsonDocument(arr).toJson(QJsonDocument::Compact));
    q.bindValue(":pid", parentNodeId);
    if (!q.exec()) {
        qCWarning(llamaStorage) << "appendMsg: Failed update children messages" << q.lastError();
        db.rollback();
        return;
    }

    // Update conversation lastModified & currNode
    // This effectively "heals" the dangling pointer in the conversations table
    q.prepare(
        "UPDATE conversations SET lastModified = (:lm), currNode = (:node) WHERE id = (:conv)");
    q.bindValue(":lm", QDateTime::currentMSecsSinceEpoch());
    q.bindValue(":node", msg.id);
    q.bindValue(":conv", msg.convId);
    if (!q.exec())
        qCWarning(llamaStorage) << "appendMsg: Failed to update conversations" << q.lastError();

    db.commit();
    m_memory.indexMessage(msg.id, msg.convId, msg.role, msg.timestamp, msg.content);
    emit messageAppended(msg, pendingId);
}

QVector<Message> Storage::filterByLeafNodeId(const QVector<Message> &msgs,
                                             qint64 leafNodeId,
                                             bool includeRoot)
{
    QHash<qint64, Message> map;
    for (const Message &m : msgs)
        map.insert(m.id, m);

    QVector<Message> res;
    Message *curr = map.contains(leafNodeId) ? &map[leafNodeId] : nullptr;
    if (!curr) {
        // no exact match - pick the latest by timestamp
        qint64 latest = -1;
        for (auto it = map.constBegin(); it != map.constEnd(); ++it)
            if (it.value().timestamp > latest) {
                curr = const_cast<Message *>(&it.value());
                latest = it.value().timestamp;
            }
    }
    while (curr) {
        if (curr->type != "root" || (curr->type == "root" && includeRoot))
            res.append(*curr);
        curr = map.contains(curr->parent) ? &map[curr->parent] : nullptr;
    }
    std::sort(res.begin(), res.end(), [](const Message &a, const Message &b) {
        return a.timestamp < b.timestamp;
    });
    return res;
}

bool Storage::updateMessageExtra(const Message &msg, const QList<QVariantMap> &extra)
{
    // Serialize the list to the same JSON format we use everywhere else.
    const QString json = serialize(extra);

    QSqlQuery q(db);
    // We use an explicit transaction - if anything fails we roll back.
    if (!db.transaction()) {
        qCWarning(llamaStorage) << "updateMessageExtra: cannot start transaction" << db.lastError();
        return false;
    }

    q.prepare("UPDATE messages "
              "SET extra = :extra "
              "WHERE id = :id");
    q.bindValue(":extra", json);
    q.bindValue(":id", msg.id);

    if (!q.exec()) {
        qCWarning(llamaStorage) << "updateMessageExtra: UPDATE failed for id" << msg.id
                                << q.lastError();
        db.rollback();
        return false;
    }

    // Commit the transaction - this will also release any locks.
    if (!db.commit()) {
        qCWarning(llamaStorage) << "updateMessageExtra: commit failed" << db.lastError();
        db.rollback();
        return false;
    }

    // Let everybody know the extra field changed.
    emit messageExtraUpdated(msg, extra);
    return true;
}

bool Storage::updateMessageContent(const Message &msg)
{
    // Serialize the timings - content is a plain string.
    const QString timingsJson = serialize(msg.timings);

    QSqlQuery q(db);
    if (!db.transaction()) {
        qCWarning(llamaStorage) << "updateMessageContent: cannot start transaction"
                                << db.lastError();
        return false;
    }

    q.prepare("UPDATE messages "
              "SET content = :content, reasoning = :reasoning, timings = :timings "
              "WHERE id = :id");
    q.bindValue(":content", msg.content);
    q.bindValue(":reasoning", msg.reasoning);
    q.bindValue(":timings", timingsJson);
    q.bindValue(":id", msg.id);

    if (!q.exec()) {
        qCWarning(llamaStorage) << "updateMessageContent: UPDATE failed for id" << msg.id
                                << q.lastError();
        db.rollback();
        return false;
    }

    if (!db.commit()) {
        qCWarning(llamaStorage) << "updateMessageContent: commit failed" << db.lastError();
        db.rollback();
        return false;
    }

    // Re-index the message (idempotent: removes the old chunks first).
    m_memory.indexMessage(msg.id, msg.convId, msg.role, msg.timestamp, msg.content);

    emit messageContentUpdated(msg);
    return true;
}

bool Storage::deleteMessageBranch(qint64 msgId)
{
    if (!db.transaction()) {
        qCWarning(llamaStorage) << "deleteMessageBranch: Failed to start transaction:"
                                << db.lastError().text();
        return false;
    }

    QVector<qint64> idsToDelete;
    QVector<qint64> stack;
    stack.push_back(msgId);

    // Find the parent of the branch root to update its children list later
    qint64 rootParentId = -1;
    QSqlQuery qParent(db);
    qParent.prepare("SELECT parent FROM messages WHERE id = :id");
    qParent.bindValue(":id", msgId);

    if (!qParent.exec()) {
        qCWarning(llamaStorage) << "deleteMessageBranch: Failed to find parent for root msgId"
                                << msgId << ":" << qParent.lastError().text();
        db.rollback();
        return false;
    } else if (qParent.next()) {
        rootParentId = qParent.value(0).toLongLong();
    }

    // Collect all IDs in the branch using the 'children' column (DFS)
    while (!stack.isEmpty()) {
        qint64 currentId = stack.takeLast();
        idsToDelete.append(currentId);

        QSqlQuery qChild(db);
        qChild.prepare("SELECT children FROM messages WHERE id = :id");
        qChild.bindValue(":id", currentId);

        if (!qChild.exec()) {
            qCWarning(llamaStorage) << "deleteMessageBranch: Failed to fetch children for msgId"
                                    << currentId << ":" << qChild.lastError().text();
            db.rollback();
            return false;
        } else if (qChild.next()) {
            QString childrenJson = qChild.value(0).toString();
            QJsonArray arr = QJsonDocument::fromJson(childrenJson.toUtf8()).array();
            for (const QJsonValue &v : arr) {
                stack.push_back(v.toInteger());
            }
        }
    }

    // If there is a parent, remove the branch root from the parent's children list
    if (rootParentId >= 0) {
        QSqlQuery qUpdateParent(db);
        qUpdateParent.prepare("SELECT children FROM messages WHERE id = :pid");
        qUpdateParent.bindValue(":pid", rootParentId);

        if (!qUpdateParent.exec()) {
            qCWarning(llamaStorage)
                << "deleteMessageBranch: Failed to fetch parent's children (parentId:"
                << rootParentId << "):" << qUpdateParent.lastError().text();
            db.rollback();
            return false;
        } else if (qUpdateParent.next()) {
            QJsonArray children
                = QJsonDocument::fromJson(qUpdateParent.value(0).toString().toUtf8()).array();

            // Remove the target msgId from the parent's array
            bool removed = false;
            for (int i = 0; i < children.size(); ++i) {
                if (children[i].toInteger() == msgId) {
                    children.removeAt(i);
                    removed = true;
                    break;
                }
            }

            if (removed) {
                qUpdateParent.prepare("UPDATE messages SET children = :c WHERE id = :pid");
                qUpdateParent.bindValue(":c",
                                        QJsonDocument(children).toJson(QJsonDocument::Compact));
                qUpdateParent.bindValue(":pid", rootParentId);

                if (!qUpdateParent.exec()) {
                    qCWarning(llamaStorage)
                        << "deleteMessageBranch: Failed to update parent's children list (parentId:"
                        << rootParentId << "):" << qUpdateParent.lastError().text();
                    db.rollback();
                    return false;
                }
            } else {
                qCWarning(llamaStorage)
                    << "deleteMessageBranch: msgId" << msgId << "not found in parent"
                    << rootParentId << "children list.";
                // We don't necessarily rollback here as it might be a data inconsistency,
                // but we log it.
            }
        }
    }

    // Delete all messages in the branch
    for (qint64 id : idsToDelete) {
        QSqlQuery qDel(db);
        qDel.prepare("DELETE FROM messages WHERE id = :id");
        qDel.bindValue(":id", id);

        if (!qDel.exec()) {
            qCWarning(llamaStorage) << "deleteMessageBranch: Failed to delete msgId" << id << ":"
                                    << qDel.lastError().text();
            db.rollback();
            return false;
        }
    }

    if (!db.commit()) {
        qCWarning(llamaStorage) << "deleteMessageBranch: Failed to commit transaction:"
                                << db.lastError().text();
        db.rollback();
        return false;
    }

    for (qint64 id : idsToDelete)
        m_memory.removeMessage(id);

    return true;
}

void Storage::setCurrentNode(const QString &convId, qint64 nodeId)
{
    QSqlQuery q(db);
    q.prepare("UPDATE conversations SET currNode = :node WHERE id = :conv");
    q.bindValue(":node", nodeId);
    q.bindValue(":conv", convId);
    if (!q.exec())
        qCWarning(llamaStorage) << "setCurrentNode: Failed to update currNode:"
                                << db.lastError().text();
}

QStringList Storage::inputHistory()
{
    QStringList res;
    QSqlQuery q(db);
    const QString select = QStringLiteral("SELECT text FROM input_history ORDER BY id DESC LIMIT %1")
                               .arg(kMaxInputHistoryEntries);
    if (q.exec(select)) {
        while (q.next())
            res << q.value(0).toString();
    } else {
        qCWarning(llamaStorage) << "inputHistory:" << q.lastError();
    }
    return res;
}

void Storage::addInputHistory(const QString &text)
{
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty())
        return;

    QSqlQuery q(db);
    q.prepare("SELECT text FROM input_history ORDER BY id DESC LIMIT 1");
    if (q.exec() && q.next() && q.value(0).toString() == trimmed)
        return; // don't add consecutive duplicates

    q.prepare("INSERT INTO input_history (text) VALUES (:text)");
    q.bindValue(":text", trimmed);
    if (!q.exec()) {
        qCWarning(llamaStorage) << "addInputHistory:" << q.lastError();
        return;
    }

    // Keep the history bounded.
    const QString cap = QStringLiteral(
        "DELETE FROM input_history WHERE id NOT IN "
        "(SELECT id FROM input_history ORDER BY id DESC LIMIT %1)")
                            .arg(kMaxInputHistoryEntries);
    if (!q.exec(cap))
        qCWarning(llamaStorage) << "addInputHistory: failed to cap history:" << q.lastError();
}

void Storage::clearInputHistory()
{
    QSqlQuery q(db);
    if (!q.exec("DELETE FROM input_history"))
        qCWarning(llamaStorage) << "clearInputHistory:" << q.lastError();
}
} // namespace LlamaCpp
