#pragma once

#include <QSqlDatabase>
#include <QString>
#include <QStringList>
#include <QVector>

namespace LlamaCpp {

//! One hit from a memory search: the best-matching chunk of a past message.
struct MemoryHit
{
    qint64 msgId = -1;
    QString convId;
    QString convName;
    QString role;
    qint64 timestamp = 0; // ms since epoch
    QString content; //!< the full body of the matched chunk (bounded by the chunk size)
};

/*! Keyword search over past chat messages, backed by a SQLite FTS5 virtual
    table (`message_chunks`) that holds line-based chunks of the visible text
    of every user and assistant message.  Storage keeps it in sync with the
    messages table.

    FTS5 may be missing from the Qt build, so init() probes for it and
    isAvailable() reports the outcome; every other method is a no-op or
    returns empty when unavailable. */
class MemoryIndex
{
public:
    explicit MemoryIndex(QSqlDatabase &db);

    //! Creates the index table and populates it from the existing messages
    //! when it is still empty (first run on an older database).
    void init();

    bool isAvailable() const { return m_available; }

    //! (Re)index one message; thinking sections are not indexed.  Removes the
    //! old chunks first, so this is idempotent.  Other roles are skipped.
    void indexMessage(qint64 msgId, const QString &convId, const QString &role,
                      qint64 timestamp, const QString &content);
    void removeMessage(qint64 msgId);
    void removeConversation(const QString &convId);

    //! Drops the index and rebuilds it from the messages table in one
    //! transaction; rolls everything back on failure, so the index is
    //! either fully rebuilt or unchanged.
    void rebuild();

    //! Up to \a limit matches for \a query (at most one chunk per message),
    //! best (BM25) first, in \a workdir conversations; \a excludeConvId is skipped.
    QVector<MemoryHit> search(const QString &query, int limit, const QString &workdir,
                              const QString &excludeConvId = {}) const;

    //! Splits \a content into indexable line-based chunks of bounded size;
    //! lines longer than the cap are hard-split.
    static QStringList chunkContent(const QString &content);
    //! A quote-safe FTS5 MATCH expression for a free-form query (the
    //! tokens are OR-ed; bm25() ranks the multi-token matches higher).
    static QString matchExpression(const QString &query);

private:
    //! Inserts the chunks of one message; returns false on a SQL failure.
    bool insertMessage(qint64 msgId, const QString &convId, const QString &role,
                       qint64 timestamp, const QString &content);
    static QString camelTokens(const QString &text);

    QSqlDatabase &m_db;
    bool m_available = false;
};

} // namespace LlamaCpp
