#include "memindex.h"

#include "llamathinkingsectionparser.h"

#include <QLoggingCategory>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>

Q_LOGGING_CATEGORY(llamaMemory, "llama.cpp.memory", QtWarningMsg)

namespace LlamaCpp {

namespace {
constexpr int kMaxChunkChars = 1500;
constexpr int kMaxQueryTokens = 12;
constexpr int kMaxSearchLimit = 15;
constexpr int kSearchOverfetch = 5; // rows scanned per wanted hit (dedup)
} // namespace

MemoryIndex::MemoryIndex(QSqlDatabase &db)
    : m_db(db)
{
}

void MemoryIndex::init()
{
    QSqlQuery q(m_db);
    const bool ok = q.exec(
        "CREATE VIRTUAL TABLE IF NOT EXISTS message_chunks USING fts5("
        "body, tokens, convId UNINDEXED, msgId UNINDEXED, role UNINDEXED, ts UNINDEXED, "
        "tokenize='porter unicode61')");
    if (!ok) {
        qCWarning(llamaMemory) << "FTS5 unavailable, memory search disabled:" << q.lastError();
        return;
    }
    m_available = true;

    // First run on an older database: populate the index from the messages.
    // rebuild() rolls back on any failure, so an interrupted rebuild leaves
    // an empty index and is picked up again here on the next start.
    int chunkCount = -1;
    if (q.exec("SELECT COUNT(*) FROM message_chunks") && q.next())
        chunkCount = q.value(0).toInt();
    int msgCount = 0;
    if (q.exec("SELECT COUNT(*) FROM messages WHERE role IN ('user','assistant')") && q.next())
        msgCount = q.value(0).toInt();
    if (chunkCount == 0 && msgCount > 0)
        rebuild();
}

QStringList MemoryIndex::chunkContent(const QString &content)
{
    QStringList chunks;
    QString current;
    const auto emitChunk = [&]() {
        const QString trimmed = current.trimmed();
        if (!trimmed.isEmpty())
            chunks << trimmed;
        current.clear();
    };
    for (const QString &line : content.split(QLatin1Char('\n'))) {
        // Hard-split lines longer than the cap (minified code, single-line
        // JSON) so every chunk stays bounded.
        for (int pos = 0; pos < line.size(); ) {
            const QString piece = line.mid(pos, qMin(kMaxChunkChars, line.size() - pos));
            pos += piece.size();
            const bool fits = current.isEmpty()
                    || current.size() + piece.size() + 1 <= kMaxChunkChars;
            if (!fits)
                emitChunk();
            current += current.isEmpty() ? piece : (QStringLiteral("\n") + piece);
        }
    }
    emitChunk();
    return chunks;
}

QString MemoryIndex::camelTokens(const QString &text)
{
    // Split camelCase and letter/digit boundaries ("getUserData", "version2")
    // so the unicode61 tokenizer sees separate words; unicode61 lowercases.
    QString out;
    out.reserve(text.size() + 16);
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        const bool split = i > 0
                && ((c.isUpper() && (text.at(i - 1).isLower() || text.at(i - 1).isDigit()))
                    || (c.isDigit() && text.at(i - 1).isLetter()));
        if (split)
            out += QLatin1Char(' ');
        out += c;
    }
    return out;
}

QString MemoryIndex::matchExpression(const QString &query)
{
    // Quote each token and OR them, so FTS5 operators in the query do
    // nothing; split camelCase tokens so they hit the tokens column.
    QStringList quoted;
    const auto addToken = [&quoted](const QString &raw) {
        if (raw.size() < 2 || quoted.size() >= kMaxQueryTokens)
            return;
        const QString q = QLatin1Char('"') + raw + QLatin1Char('"');
        if (!quoted.contains(q))
            quoted << q;
    };
    const auto addRun = [&addToken](const QString &run) {
        addToken(run);
        const QString split = camelTokens(run);
        if (split != run)
            for (const QString &part : split.split(QLatin1Char(' '), Qt::SkipEmptyParts))
                addToken(part);
    };
    QString run;
    for (const QChar c : query) {
        if (!c.isLetterOrNumber()) {
            addRun(run);
            run.clear();
        } else {
            run += c;
        }
    }
    addRun(run);
    return quoted.join(QLatin1String(" OR "));
}

void MemoryIndex::indexMessage(qint64 msgId, const QString &convId, const QString &role,
                               qint64 timestamp, const QString &content)
{
    if (!m_available || (role != "user" && role != "assistant"))
        return;
    removeMessage(msgId);
    insertMessage(msgId, convId, role, timestamp, content);
}

bool MemoryIndex::insertMessage(qint64 msgId, const QString &convId, const QString &role,
                                qint64 timestamp, const QString &content)
{
    // Only the visible reply is indexed: the thinking text is a rephrasing of
    // the question and would drown the answer in the ranking.
    const QString visible = ThinkingSectionParser::stripThinkingSections(content);
    const QStringList chunks = chunkContent(visible);
    if (chunks.isEmpty())
        return true;

    QSqlQuery q(m_db);
    q.prepare("INSERT INTO message_chunks (body, tokens, convId, msgId, role, ts) "
              "VALUES (:body, :tokens, :conv, :id, :role, :ts)");
    q.bindValue(":conv", convId);
    q.bindValue(":id", QString::number(msgId));
    q.bindValue(":role", role);
    q.bindValue(":ts", QString::number(timestamp));
    for (const QString &chunk : chunks) {
        q.bindValue(":body", chunk);
        q.bindValue(":tokens", camelTokens(chunk));
        if (!q.exec()) {
            qCWarning(llamaMemory) << "indexMessage:" << q.lastError();
            return false;
        }
    }
    return true;
}

void MemoryIndex::removeMessage(qint64 msgId)
{
    if (!m_available)
        return;
    QSqlQuery q(m_db);
    q.prepare("DELETE FROM message_chunks WHERE msgId = :id");
    q.bindValue(":id", QString::number(msgId));
    if (!q.exec())
        qCWarning(llamaMemory) << "removeMessage:" << q.lastError();
}

void MemoryIndex::removeConversation(const QString &convId)
{
    if (!m_available)
        return;
    QSqlQuery q(m_db);
    q.prepare("DELETE FROM message_chunks WHERE convId = :conv");
    q.bindValue(":conv", convId);
    if (!q.exec())
        qCWarning(llamaMemory) << "removeConversation:" << q.lastError();
}

void MemoryIndex::rebuild()
{
    if (!m_available)
        return;
    // One transaction: a big history must not fsync per chunk, and a failure
    // rolls everything back so init() re-runs the rebuild on the next start.
    if (!m_db.transaction()) {
        qCWarning(llamaMemory) << "rebuild: cannot start transaction" << m_db.lastError();
        return;
    }
    QSqlQuery q(m_db);
    if (!q.exec("DELETE FROM message_chunks")) {
        qCWarning(llamaMemory) << "rebuild:" << q.lastError();
        m_db.rollback();
        return;
    }
    q.prepare("SELECT id, convId, role, timestamp, content FROM messages "
              "WHERE role IN ('user','assistant')");
    if (!q.exec()) {
        qCWarning(llamaMemory) << "rebuild:" << q.lastError();
        m_db.rollback();
        return;
    }
    bool ok = true;
    while (ok && q.next())
        ok = insertMessage(q.value(0).toLongLong(), q.value(1).toString(),
                           q.value(2).toString(), q.value(3).toLongLong(),
                           q.value(4).toString());
    if (!ok) {
        m_db.rollback();
        return;
    }
    m_db.commit();
}

QVector<MemoryHit> MemoryIndex::search(const QString &query, int limit,
                                       const QString &workdir,
                                       const QString &excludeConvId) const
{
    QVector<MemoryHit> res;
    if (!m_available)
        return res;
    const QString match = matchExpression(query);
    if (match.isEmpty())
        return res;

    // Overfetch, then keep only the best chunk per message; the hit carries
    // the full chunk body, not a snippet window.
    const int wanted = qBound(1, limit, kMaxSearchLimit);
    QString sql = QStringLiteral(
        "SELECT mc.msgId, mc.convId, mc.role, mc.ts, mc.body, c.name "
        "FROM (SELECT message_chunks.msgId, message_chunks.convId, "
        "       message_chunks.role, message_chunks.ts, message_chunks.body "
        "       FROM message_chunks "
        "       JOIN conversations c ON c.id = message_chunks.convId "
        "       WHERE message_chunks MATCH :q AND c.workdir = :workdir ");
    if (!excludeConvId.isEmpty())
        sql += QStringLiteral("AND c.id != :exclude ");
    // bm25() weights: the body beats the camelCase-split tokens column.
    sql += QStringLiteral(
        "ORDER BY bm25(message_chunks, 1.0, 0.1) LIMIT :lim) mc "
        "JOIN conversations c ON c.id = mc.convId");
    QSqlQuery q(m_db);
    q.prepare(sql);
    q.bindValue(":q", match);
    q.bindValue(":workdir", workdir);
    if (!excludeConvId.isEmpty())
        q.bindValue(":exclude", excludeConvId);
    q.bindValue(":lim", wanted * kSearchOverfetch);
    if (!q.exec()) {
        qCWarning(llamaMemory) << "search:" << q.lastError();
        return res;
    }
    QSet<qint64> seenMessages;
    while (q.next() && res.size() < wanted) {
        const qint64 msgId = q.value(0).toLongLong();
        if (seenMessages.contains(msgId))
            continue;
        seenMessages.insert(msgId);
        MemoryHit hit;
        hit.msgId = msgId;
        hit.convId = q.value(1).toString();
        hit.role = q.value(2).toString();
        hit.timestamp = q.value(3).toLongLong();
        hit.content = q.value(4).toString();
        hit.convName = q.value(5).toString();
        res.append(hit);
    }
    return res;
}

} // namespace LlamaCpp
