#include "modelintegrity.h"

#include "llamaserver.h"
#include "llamatr.h"

#include <utils/filepath.h>

#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QUrl>

#include <QtConcurrent>

#include <memory>

namespace LlamaCpp {

namespace {

// The commit of a cache repo's active ref ("" when missing or unreadable).
QString readRef(const QString &repoDir, const QString &ref)
{
    QFile file(QDir(repoDir).filePath(QStringLiteral("refs/%1").arg(ref)));
    if (!file.open(QFile::ReadOnly | QFile::Text))
        return {};
    return QString::fromUtf8(file.readLine()).trimmed();
}

// The snapshot commits to look at: the active ref's commit first (the one
// the server lists), then the remaining snapshots.
QStringList snapshotCommits(const QString &repoDir, const QString &ref)
{
    QStringList commits;
    const QString commit = readRef(repoDir, ref);
    if (!commit.isEmpty())
        commits << commit;
    const QDir snapshots(QDir(repoDir).filePath(QStringLiteral("snapshots")));
    for (const QString &dir : snapshots.entryList(QDir::Dirs | QDir::NoDotAndDotDot,
                                                  QDir::Name))
        if (!commits.contains(dir))
            commits << dir;
    return commits;
}

// The url path without the leading slash, split on '/' (QUrl has no
// pathSegments() in Qt 6).
QStringList urlPathParts(const QUrl &url)
{
    return url.path().mid(1).split(QLatin1Char('/'), Qt::SkipEmptyParts);
}

} // namespace

// The snapshot entries of the Hugging Face cache are symlinks to
// ../../blobs/<oid>; the oid of an LFS file is the sha256 of its content,
// so the expected hash is in the file name (no network needed). A git
// object's 40-hex oid is not a content sha256.
QString expectedSha256For(const QString &path)
{
    const Utils::FilePath file = Utils::FilePath::fromString(path);
    if (!file.isSymLink())
        return {};
    const QString name = file.symLinkTarget().fileName();
    if (name.size() != 64)
        return {};
    const QString lower = name.toLower();
    for (const QChar c : lower) {
        if ((c < QLatin1Char('0') || c > QLatin1Char('9'))
            && (c < QLatin1Char('a') || c > QLatin1Char('f')))
            return {};
    }
    return lower;
}

QString localPathForResolveUrl(const QUrl &url, const QString &cacheDir)
{
    // <host>/<org>/<repo>/resolve/<ref>/<path>; the host is any (a mirror via
    // HF_ENDPOINT downloads into the same cache layout).
    const QStringList parts = urlPathParts(url);
    if (parts.size() < 5 || parts.at(2) != QLatin1String("resolve"))
        return {};
    const QString repo = parts.at(0) + QLatin1Char('/') + parts.at(1);
    const QString ref = parts.at(3);
    const QString file = parts.mid(4).join(QLatin1Char('/'));
    QString repoName = repo;
    repoName.replace(QLatin1String("/"), QLatin1String("--"));
    const QString repoDir = QDir(cacheDir).filePath(
        QStringLiteral("models--%1").arg(repoName));
    const QDir snapshots(QDir(repoDir).filePath(QStringLiteral("snapshots")));
    for (const QString &commit : snapshotCommits(repoDir, ref)) {
        const QString path = snapshots.filePath(commit + QLatin1Char('/') + file);
        if (QFileInfo::exists(path))
            return path;
    }
    return {};
}

QString sha256OfFile(const QString &path,
                     std::function<void(qint64, qint64)> onProgress)
{
    QFile file(path);
    if (!file.open(QFile::ReadOnly))
        return {};
    const qint64 total = file.size();
    qint64 read = 0;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray chunk(8 * 1024 * 1024, 0);
    while (true) {
        const qint64 n = file.read(chunk.data(), chunk.size());
        if (n < 0)
            return {};
        if (n == 0)
            break;
        hash.addData(QByteArrayView(chunk.constData(), n));
        read += n;
        if (onProgress)
            onProgress(read, total);
    }
    return QString::fromLatin1(hash.result().toHex());
}

QString quantFromPath(const QString &relativePath)
{
    for (const QString &component : relativePath.split(QLatin1Char('/'))) {
        const QString quant = quantFromFileName(component);
        if (!quant.isEmpty())
            return quant;
    }
    return {};
}

ModelIntegrity::ModelIntegrity(QObject *parent)
    : QObject(parent)
{
}

bool ModelIntegrity::verifyDownload(const QString &modelId, const QStringList &urls)
{
    QList<FileCheck> checks;
    QStringList seen;
    for (const QString &url : urls) {
        if (url.isEmpty() || seen.contains(url))
            continue;
        seen << url;
        FileCheck check;
        check.url = url;
        check.localPath = localPathForResolveUrl(QUrl(url), hfHubCacheDir());
        checks.append(check);
    }
    return startChecks(modelId, checks.isEmpty() ? filesForModel(modelId) : checks,
                       /* manual */ false);
}

bool ModelIntegrity::verifyModel(const QString &modelId)
{
    return startChecks(modelId, filesForModel(modelId), /* manual */ true);
}

QString ModelIntegrity::noteFor(const QString &modelId) const
{
    return m_notes.value(modelId);
}

void ModelIntegrity::clearNote(const QString &modelId)
{
    m_notes.remove(modelId);
}

bool ModelIntegrity::isChecking(const QString &modelId) const
{
    return m_busy && m_modelId == modelId;
}

bool ModelIntegrity::isChecking() const
{
    return m_busy;
}

ModelIntegrity::Progress ModelIntegrity::progressFor(const QString &modelId) const
{
    return isChecking(modelId) ? m_progress : Progress{};
}

QList<ModelIntegrity::FileCheck> ModelIntegrity::filesForModel(const QString &modelId)
{
    // "org/repo:tag": the snapshot files whose quant tag matches (the file
    // name or a path component, so per-quant subdirectories match too); when
    // the tag matches nothing (or the id carries none), all the model files.
    const int colon = modelId.lastIndexOf(QLatin1Char(':'));
    const QString repo = colon > 0 ? modelId.left(colon) : modelId;
    const QString tag = colon > 0 ? modelId.mid(colon + 1) : QString();
    if (repo.isEmpty())
        return {};
    QString repoName = repo;
    repoName.replace(QLatin1String("/"), QLatin1String("--"));
    const QString repoDir = QDir(hfHubCacheDir()).filePath(
        QStringLiteral("models--%1").arg(repoName));
    const QDir snapshots(QDir(repoDir).filePath(QStringLiteral("snapshots")));
    for (const QString &commit : snapshotCommits(repoDir, QStringLiteral("main"))) {
        const QDir commitDir(snapshots.filePath(commit));
        if (!commitDir.exists())
            continue;
        QList<FileCheck> matched;
        QList<FileCheck> all;
        QDirIterator it(commitDir.absolutePath(), QDir::Files,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            const QFileInfo info = it.fileInfo();
            const QString name = info.fileName();
            if (!name.endsWith(QLatin1String(".gguf"), Qt::CaseInsensitive)
                || isModelSidecar(name))
                continue;
            const QString rel = commitDir.relativeFilePath(info.absoluteFilePath())
                                    .replace(QLatin1Char('\\'), QLatin1Char('/'));
            FileCheck check;
            check.url = QStringLiteral("https://huggingface.co/%1/resolve/main/%2")
                            .arg(repo, rel);
            check.localPath = info.absoluteFilePath();
            all.append(check);
            if (tag.isEmpty() || quantFromPath(rel) == tag)
                matched.append(check);
        }
        if (matched.isEmpty() && !all.isEmpty())
            matched = all; // the tag is not in the file names: verify the repo's files
        if (!matched.isEmpty())
            return matched;
    }
    return {};
}

bool ModelIntegrity::startChecks(const QString &modelId, const QList<FileCheck> &files,
                                 bool manual)
{
    if (m_busy)
        return false; // one run at a time; a request for a checking model is dropped
    m_modelId = modelId;
    m_manual = manual;
    if (files.isEmpty()) {
        // The files are gone: nothing to verify (an old note stays, the files
        // are not claimed good).
        finish(Result::Unverifiable,
               Tr::tr("No model files to verify (the files are not in the "
                      "model cache)."));
        return true;
    }
    ++m_generation; // the queued callbacks of a previous run die
    m_busy = true;
    m_checks = files;
    for (FileCheck &check : m_checks)
        check.expectedSha256 = expectedSha256For(check.localPath);
    m_index = 0;
    m_progress = Progress{0, 1, int(files.size())};
    emit progress(modelId, m_progress);
    checkNext();
    return true;
}

void ModelIntegrity::checkNext()
{
    if (m_index >= m_checks.size()) {
        QStringList problems;
        int verified = 0;
        int skipped = 0;
        for (const FileCheck &check : m_checks) {
            if (!check.problem.isEmpty())
                problems << check.problem;
            else if (check.skipped)
                ++skipped;
            else
                ++verified;
        }
        if (!problems.isEmpty())
            finish(Result::Failed, problems.join(QStringLiteral("; ")));
        else if (verified == 0)
            // "passed" would be a lie: nothing was actually verified.
            finish(Result::Unverifiable,
                   Tr::tr("No file could be verified by sha256 (%1 not "
                          "verifiable: the cache does not record the "
                          "published sha256 for them, e.g. when it stores "
                          "plain files instead of symlinks to the blobs).")
                       .arg(skipped));
        else
            finish(Result::Passed,
                   Tr::tr("Integrity check passed: %1 file(s) verified by "
                          "sha256%2.")
                       .arg(verified)
                       .arg(skipped > 0
                                ? Tr::tr(", %1 not verifiable").arg(skipped)
                                : QString()));
        return;
    }
    FileCheck &check = m_checks[m_index];
    if (check.localPath.isEmpty()) {
        check.problem = Tr::tr("%1: the file is not in the model cache")
                            .arg(QUrl(check.url).fileName());
        ++m_index;
        checkNext();
        return;
    }
    if (check.expectedSha256.isEmpty()) {
        // No expected sha256 in the cache layout: not verifiable, not broken.
        check.skipped = true;
        ++m_index;
        checkNext();
        return;
    }
    hashFile(m_index);
}

void ModelIntegrity::hashFile(int index)
{
    const int generation = m_generation;
    const QString path = m_checks.at(index).localPath;
    const int totalFiles = m_checks.size();
    // One queued emit per percent step (the hash runs on a worker thread;
    // the shared int outlives this function).
    auto lastPercent = std::make_shared<int>(-1);
    // The future is not needed: the generation counter invalidates the
    // result if the check is cancelled or restarted.
    Q_UNUSED(QtConcurrent::run([this, generation, index, path, totalFiles, lastPercent] {
        const QString sha = sha256OfFile(path, [this, generation, index, totalFiles,
                                                lastPercent](qint64 read, qint64 total) {
            const int percent = total > 0
                                    ? qBound(0, int(100.0 * (index + double(read) / total)
                                                       / totalFiles),
                                              99)
                                    : 99;
            if (percent == *lastPercent)
                return;
            *lastPercent = percent;
            QMetaObject::invokeMethod(this,
                                      [this, generation, index, totalFiles, percent] {
                                          if (generation != m_generation || !m_busy)
                                              return;
                                          m_progress =
                                              Progress{percent, index + 1, totalFiles};
                                          emit progress(m_modelId, m_progress);
                                      },
                                      Qt::QueuedConnection);
        });
        QMetaObject::invokeMethod(this,
                                  [this, generation, index, path, sha] {
                                      if (generation != m_generation || !m_busy)
                                          return;
                                      FileCheck &check = m_checks[index];
                                      if (sha.isEmpty())
                                          check.problem = Tr::tr(
                                              "%1: the file could not be read")
                                                              .arg(QFileInfo(path)
                                                                      .fileName());
                                      else if (sha != check.expectedSha256)
                                          check.problem = Tr::tr(
                                              "%1: the sha256 does not match the "
                                              "published one - the download is "
                                              "corrupt")
                                                              .arg(QFileInfo(path)
                                                                      .fileName());
                                      // Advance: without it checkNext() would
                                      // hash the same file again, forever.
                                      ++m_index;
                                      checkNext();
                                  },
                                  Qt::QueuedConnection);
    }));
}

void ModelIntegrity::finish(Result result, const QString &message)
{
    m_busy = false;
    m_progress = Progress{};
    if (result == Result::Passed)
        m_notes.remove(m_modelId); // a passed manual check clears the old note
    else if (result == Result::Failed)
        m_notes.insert(m_modelId, message);
    // Unverifiable: nothing is claimed broken; an old note stays.
    emit finished(m_modelId, result, message, m_manual);
}

ModelIntegrity &integrity()
{
    static ModelIntegrity theIntegrity;
    return theIntegrity;
}

} // namespace LlamaCpp
