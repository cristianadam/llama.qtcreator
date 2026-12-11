#include "modelintegrity.h"

#include "llamaconstants.h"
#include "llamaserver.h"
#include "llamatr.h"

#include <coreplugin/progressmanager/progressmanager.h>

#include <utils/filepath.h>

#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QUrl>

#include <QtTaskTree/QTaskTree>
#include <QtTaskTree/qthreadfunctiontask.h>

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

qint64 contentSizeOf(const QString &path)
{
    // Via an open handle, which follows symlinks on every platform: on
    // Windows QFileInfo::size() reports 0 for the cache's symlinks.
    QFile file(path);
    if (!file.open(QFile::ReadOnly))
        return 0;
    return file.size();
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

ModelIntegrity::~ModelIntegrity()
{
    // A running check cannot be cancelled; block until its tree is done, so no
    // worker or queued callback can outlive this object.
    if (m_busy && m_tree) {
        QEventLoop loop;
        QObject::connect(m_tree, &QtTaskTree::QTaskTree::done, &loop, &QEventLoop::quit);
        loop.exec();
    }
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
    m_brokenFiles.remove(modelId);
}

QStringList ModelIntegrity::brokenFilesFor(const QString &modelId) const
{
    return m_brokenFiles.value(modelId);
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
    // Taskbar/Dock progress (Qt Creator's task view gets the same task), like a download's.
    // Skipped when the Core plugin is not initialized (test binaries).
    if (Core::ProgressManager::instance()) {
        m_future = std::make_unique<QFutureInterface<void>>();
        m_future->setProgressRange(0, 100);
        Core::ProgressManager::addTask(m_future->future(),
                                       Tr::tr("Verifying %1").arg(modelId),
                                       Constants::LLAMACPP_TASK_MODEL_VERIFY,
                                       Core::ProgressManager::ShowInApplicationIcon);
        m_future->reportStarted();
    }
    m_checks = files;
    m_hashable.clear();
    m_readBytes.clear();
    m_totalBytes = 0;
    m_completed = 0;
    m_lastPercent = -1;
    for (int i = 0; i < m_checks.size(); ++i) {
        FileCheck &check = m_checks[i];
        check.expectedSha256 = expectedSha256For(check.localPath);
        m_readBytes.append(nullptr);
        if (check.localPath.isEmpty()) {
            check.problem = Tr::tr("%1: the file is not in the model cache")
                                .arg(QUrl(check.url).fileName());
            ++m_completed;
        } else if (check.expectedSha256.isEmpty()) {
            // No expected sha256 in the cache layout: not verifiable, not broken.
            check.skipped = true;
            ++m_completed;
        } else {
            const qint64 size = contentSizeOf(check.localPath);
            m_totalBytes += size;
            m_readBytes[i] = std::make_shared<std::atomic<qint64>>(0);
            m_hashable.append(i);
        }
    }
    m_progress = Progress{0, 1, int(files.size())};
    emit progress(modelId, m_progress);
    if (m_hashable.isEmpty())
        aggregateAndFinish();
    else
        startHashing();
    return true;
}

void ModelIntegrity::aggregateAndFinish()
{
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
}

void ModelIntegrity::startHashing()
{
    const int generation = m_generation;
    // Copy the future pointer like the other progress inputs below (the main
    // thread resets the member in finish()); it stays valid until the tree is done.
    QFutureInterface<void> *const future = m_future.get();
    const int workers = qBound(1, int(QThread::idealThreadCount() / 2), 4);
    QtTaskTree::GroupItems items;
    items << QtTaskTree::ParallelLimit(workers);
    for (const int index : std::as_const(m_hashable)) {
        const QString path = m_checks.at(index).localPath;
        const std::shared_ptr<std::atomic<qint64>> readBytes = m_readBytes.at(index);
        // Copy the progress inputs: the workers must not read members the main
        // thread could touch once this run is over.
        const QVector<std::shared_ptr<std::atomic<qint64>>> readBytesAll = m_readBytes;
        const qint64 totalBytes = m_totalBytes;
        // The setup lambda forwards `generation` to the thread function below.
        const auto onSetup = [this, generation, path, readBytes, readBytesAll, totalBytes, future](
                                 QtTaskTree::QThreadFunction<QString> &task) {
            task.setThreadFunctionData(
                [this, generation, path, readBytes, readBytesAll, totalBytes, future] {
                    // Byte-weighted progress over all files (hashed in parallel).
                    return sha256OfFile(
                        path,
                        [this, generation, readBytes, readBytesAll, totalBytes, future](qint64 read, qint64) {
                            readBytes->store(read);
                            qint64 done = 0;
                            for (const auto &bytes : readBytesAll)
                                if (bytes)
                                    done += bytes->load(std::memory_order_relaxed);
                            const int percent = totalBytes > 0
                                                    ? qBound(0, int(100.0 * done / totalBytes),
                                                             99)
                                                    : 99;
                            // Racy throttle: two workers may emit the same percent twice - harmless.
                            if (percent == m_lastPercent.load(std::memory_order_relaxed))
                                return;
                            m_lastPercent.store(percent, std::memory_order_relaxed);
                            if (future)
                                future->setProgressValue(percent);
                            QMetaObject::invokeMethod(
                                this, [this, generation, percent] {
                                    if (generation != m_generation || !m_busy)
                                        return;
                                    m_progress = Progress{percent,
                                                          m_completed.load(std::memory_order_relaxed) + 1,
                                                          int(m_checks.size())};
                                    emit progress(m_modelId, m_progress);
                                },
                                Qt::QueuedConnection);
                        });
                });
        };
        // Main thread, when this file's hashing task is done.
        const auto onDone = [this, generation, index](
                                const QtTaskTree::QThreadFunction<QString> &task) {
            // Defensive: a superseded run must not touch the new run's state.
            if (generation != m_generation || !m_busy)
                return;
            const QString sha = task.result();
            FileCheck &check = m_checks[index];
            const QString name = QUrl(check.url).fileName();
            if (sha.isEmpty())
                check.problem = Tr::tr("%1: the file could not be read").arg(name);
            else if (sha != check.expectedSha256) {
                check.problem =
                    Tr::tr("%1: the sha256 does not match the published one - "
                           "the download is corrupt")
                        .arg(name);
                check.shaMismatch = true;
            }
            ++m_completed;
        };
        items << QtTaskTree::QThreadFunctionTask<QString>(onSetup, onDone);
    }
    auto *const tree =
        new QtTaskTree::QTaskTree(QtTaskTree::Group{std::move(items)}, this);
    m_tree = tree;
    // The tree must not be destroyed from its own done handler (QTCREATORBUG-30204),
    // so ownership is handed to the event loop.
    QObject::connect(tree, &QtTaskTree::QTaskTree::done, this,
                     [this, tree](QtTaskTree::DoneWith) {
                         m_tree = nullptr;
                         tree->deleteLater();
                         aggregateAndFinish();
                     },
                     Qt::SingleShotConnection);
    tree->start();
}

void ModelIntegrity::finish(Result result, const QString &message)
{
    m_busy = false;
    m_progress = Progress{};
    if (m_future) {
        m_future->reportFinished();
        m_future.reset();
    }
    if (result == Result::Passed) {
        m_notes.remove(m_modelId); // a passed manual check clears the old note
        m_brokenFiles.remove(m_modelId);
    } else if (result == Result::Failed) {
        m_notes.insert(m_modelId, message);
        // The re-download removes only the provably corrupt files (sha256
        // mismatch); a read failure may be transient, so it is not claimed.
        QStringList broken;
        for (const FileCheck &check : m_checks) {
            if (check.shaMismatch && !check.localPath.isEmpty())
                broken << check.localPath;
        }
        m_brokenFiles.insert(m_modelId, broken);
    }
    // Unverifiable: nothing is claimed broken; an old note stays.
    emit finished(m_modelId, result, message, m_manual);
}

ModelIntegrity &integrity()
{
    static ModelIntegrity theIntegrity;
    return theIntegrity;
}

} // namespace LlamaCpp
