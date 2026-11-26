#pragma once

#include <QByteArray>
#include <QCache>
#include <QList>
#include <QString>
#include <QStringList>

namespace LlamaCpp {
namespace Fim {

// Separator placed between the middle and suffix parts of the context when hashing.
// Any distinctive character works, but it must be identical everywhere hashes are computed.
extern const QString kContextSeparator;

// Compute how similar two chunks of text are: 0 - no similarity, 1 - high
// similarity. Token-based Sørensen-Dice measure (tokens are runs of word
// characters), mirroring llama.vim s:chunk_sim.
double chunkSim(const QStringList &c0, const QStringList &c1);

// Compute the SHA-256 hashes of a local context (prefix/middle/suffix), including variants with
// the first few prefix lines trimmed (they match completions when the cursor moved up a bit).
QByteArrayList contextHashes(const QString &prefix, const QString &middle, const QString &suffix);

// Split a raw /infill response into individual completion responses: n_cmpl == 1 is a single
// object, n_cmpl > 1 an array. Falls back to a list with the raw response when nothing parses.
QList<QByteArray> splitResponse(const QByteArray &raw);

// A cache of completion responses: avoids re-computing and lets you cycle through several for one
// context. Each key is a ring buffer of up to nCmpl (deduplicated); QCache evicts LRU keys past setMaxCost().
class ResultCache
{
public:
    void setMaxCost(qint64 cost) { m_cache.setMaxCost(cost); }
    qint64 size() const { return m_cache.size(); }
    void clear() { m_cache.clear(); }

    // Return the cached completions for the key (may be null/empty), updating the
    // LRU order.
    QList<QByteArray> *operator[](const QByteArray &key) { return m_cache[key]; }

    // Read-only lookup that does not update the LRU order.
    const QList<QByteArray> *find(const QByteArray &key) const { return m_cache[key]; }

    // Return the cached completions for the key, updating the LRU order (like
    // llama.vim s:cache_get), or nullptr without creating an entry.
    QList<QByteArray> *lookup(const QByteArray &key);

    // True if at least one of the keys maps to a non-empty list of completions.
    bool containsAny(const QByteArrayList &keys);

    // Split the raw response and insert the individual completions into the ring
    // buffers of all the given keys (see contextHashes()).
    void insert(const QByteArrayList &keys, const QByteArray &response, int nCmpl);

private:
    QCache<QByteArray, QList<QByteArray>> m_cache;
};

} // namespace Fim
} // namespace LlamaCpp
