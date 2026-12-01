#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>

namespace LlamaCpp {

// The local cache path of a resolve url ("" when the url is not a
// <org>/<repo>/resolve/<ref>/<path> url or the file is not in the cache).
QString localPathForResolveUrl(const QUrl &url, const QString &cacheDir);

// The sha256 expected of a cache snapshot file: the snapshot entries are
// symlinks to ../../blobs/<oid>, and the LFS oid is the sha256 of the
// content ("" for a plain file or a git object's 40-hex oid).
QString expectedSha256For(const QString &path);

// The sha256 of a file, streamed in chunks ("" when unreadable); \a onProgress
// gets (bytes read, total size) per chunk.
QString sha256OfFile(const QString &path,
                     std::function<void(qint64 bytesRead, qint64 totalSize)> onProgress = {});

// The quant tag of a repo-relative path (the file name or a path component,
// so per-quant subdirectories like "Q4_K_M/model.gguf" match too).
QString quantFromPath(const QString &relativePath);

// Verifies model files against the SHA256 the Hugging Face cache layout
// records for them (the blobs/<oid> symlink names): llama-server's
// downloader never checks the content (its etag only).
class ModelIntegrity : public QObject
{
    Q_OBJECT
public:
    explicit ModelIntegrity(QObject *parent = nullptr);

    // The result of a verification run.
    enum class Result
    {
        Passed, // the files hash to the expected sha256
        Failed, // a file is corrupt, unreadable or missing
        Unverifiable, // nothing could be verified (no expected sha256)
    };

    // Verifies the files of a finished download (\a urls from the progress
    // events; by quant tag when there are none). False when a check is
    // already running (dropped, the old note stays).
    bool verifyDownload(const QString &modelId, const QStringList &urls);
    // Verifies the cached files of a "repo:quant" model (manual action).
    // False when a check is already running.
    bool verifyModel(const QString &modelId);

    // The progress of a check: the percent over all the files (0..99, -1
    // when not running) and the file being checked (1-based).
    struct Progress
    {
        int percent = -1;
        int file = 0;
        int fileCount = 0;
    };

    // The verification problem of \a modelId ("" when verified or unknown).
    QString noteFor(const QString &modelId) const;
    void clearNote(const QString &modelId);
    bool isChecking(const QString &modelId) const;
    // Whether a check runs at all.
    bool isChecking() const;
    // The progress of the check of \a modelId.
    Progress progressFor(const QString &modelId) const;

signals:
    // A verification run finished (main thread); \a manual is true for the
    // "Verify integrity" action (the post-download check is automatic).
    void finished(const QString &modelId, Result result, const QString &message, bool manual);
    // The progress of the running check (main thread).
    void progress(const QString &modelId, const Progress &progress);

private:
    struct FileCheck
    {
        QString url; // the resolve url (the display name)
        QString localPath; // "" when it could not be resolved
        QString expectedSha256; // from the blobs/<oid> symlink name; "" when not verifiable
        QString problem; // set when the file is broken
        bool skipped = false; // no expected sha256 to verify against
    };

    // The snapshot files of a cached "repo:quant" model (by quant tag, or
    // all the model files when the tag matches nothing).
    static QList<FileCheck> filesForModel(const QString &modelId);

    bool startChecks(const QString &modelId, const QList<FileCheck> &files, bool manual);
    void checkNext();
    void hashFile(int index);
    void finish(Result result, const QString &message);

    QHash<QString, QString> m_notes;
    QString m_modelId;
    QList<FileCheck> m_checks;
    int m_index = 0;
    int m_generation = 0; // a new run invalidates the queued callbacks of the old one
    bool m_busy = false;
    bool m_manual = false; // the run came from the "Verify integrity" action
    Progress m_progress;
};

ModelIntegrity &integrity();

} // namespace LlamaCpp
