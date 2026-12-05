#pragma once

#include <QFutureInterface>
#include <QNetworkAccessManager>
#include <QObject>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <functional>
#include <memory>

class QNetworkReply;
class QTimer;

namespace Utils {
class Environment;
class Process;
}

namespace LlamaCpp {

// A model of the managed server (its GET /models answer) plus the details
// of the local file behind it.
struct ServerModel
{
    QString id;
    QString status; // unloaded|loading|loaded|sleeping|downloading|incomplete
    int contextLength = 0;
    QStringList inputModalities;
    QString source; // local|models_dir|cache|preset
    bool canRemove = false;
    QString path;
    qint64 sizeBytes = 0;
    // A failed load: the server keeps the value "unloaded" and reports
    // status.failed/exit_code next to it (the child process crashed).
    bool failed = false;
    int exitCode = 0;
    // A plugin-side problem (the integrity check failed), filled in from
    // ModelIntegrity; empty when the model is fine or unknown.
    QString note;
};

// True when two model ids name the same model: a missing quant suffix is
// ignored, but two ids that both carry a suffix must match exactly.
bool sameModelId(const QString &a, const QString &b);

// The quantization label of a .gguf file name ("" when none is recognized;
// a "Q" only counts when followed by digits, so "Qwen2.5" is not a quant).
QString quantFromFileName(const QString &fileName);

// The "data" array of a GET /models answer.
QList<ServerModel> parseModelsResponse(const QByteArray &json);

// The .gguf models of a --models-dir, the way the server lists them
// (top-level files by stem, subdirectories by name).
QList<ServerModel> scanModelsDirectory(const QString &dir);

// A companion file (projector, calibration, draft model), not a model.
bool isModelSidecar(const QString &fileName);

// The Hugging Face cache the server downloads into: the same environment
// resolution as llama.cpp (LLAMA_CACHE, HF_HUB_CACHE, ...).
QString hfHubCacheDir();

// "" when \a dir's volume has at least \a requiredBytes free (or the size is
// unknown); otherwise the "needs X, only Y free" message.
QString diskSpaceError(qint64 requiredBytes, const QString &dir);

// An actionable version of a raw download failure (a gated or missing repo,
// a rate limit, a full disk, a lost connection); the input when none matches.
QString classifyDownloadFailure(const QString &message);

QString formatByteSize(qint64 bytes);

// The address to connect to when the server listens on \a host (a wildcard
// bind is reached through localhost).
QString serverConnectAddress(const QString &host);

// Shell-like split: whitespace separated, double quotes group.
QStringList tokenizeServeArguments(const QString &arguments);

// The serve command line. A "llama-server" runs with the flags directly;
// any other binary gets the "serve" subcommand. The extra arguments are
// appended last, so they win on repeated flags.
QStringList buildServeArguments(const QString &binaryName,
                                const QString &host,
                                int port,
                                const QString &modelsDir,
                                const QString &extraArguments);

// The "b<build>" tag of a --version output ("" when unrecognizable).
QString parseVersionTag(const QString &versionOutput);

// One event of the router's /models/sse stream.
struct ModelSseEvent
{
    QString event; // model_status|status_change|download_progress|download_finished|...
    QString model; // the model id ("*" for models_reload)
    QJsonObject data; // the event's "data" field ({} when absent)
};

// The complete events of a /models/sse byte chunk; \a buffer carries the partial block between chunks.
QList<ModelSseEvent> parseModelSseChunk(QString &buffer, const QByteArray &chunk);

// The done/total bytes of a download_progress event, summed over the urls of its "progress" map.
void downloadProgressTotals(const QJsonObject &data, qint64 *done, qint64 *total);

// The server's process environment: system environment, the chat API key and
// HF token (when set), and forced log colors (the server colorizes on a tty).
Utils::Environment serverProcessEnvironment(const QString &apiKey,
                                            const QString &hfToken = {});

// The llama-server process the plugin manages: it runs the binary found by
// LlamaRuntime, watches /health until it answers, and streams its output to the
// "llama.cpp" pane; a set chat API key is passed as LLAMA_API_KEY.
class LlamaServer : public QObject
{
    Q_OBJECT
public:
    enum class State
    {
        Stopped,
        Starting, // process is up, waiting for the first /health answer
        Running,
        Failed
    };

    explicit LlamaServer(QObject *parent = nullptr);

    State state() const { return m_state; }
    QString errorMessage() const { return m_errorMessage; }
    QString binaryPath() const { return m_binaryPath; }

    // The models the running server reports (empty while stopped).
    QList<ServerModel> models() const { return m_models; }
    bool isRefreshingModels() const { return m_modelReply != nullptr; }
    // Re-reads the model list; \a reload also makes the server rescan the
    // models directory.
    void refreshModels(bool reload = false);

    // Model operations against the running server; failures report modelActionFailed().
    void loadModel(const QString &modelId);
    void unloadModel(const QString &modelId);
    void removeModel(const QString &modelId);

    // Downloads \a modelId ("repo:quant") through the server; the progress comes over /models/sse. One download at a time.
    void downloadModel(const QString &modelId);
    void cancelDownload();
    bool isDownloading() const { return m_downloading; }
    QString downloadingModel() const { return m_downloadingModel; }
    // Removes the model's files and downloads it again: a plain download of a
    // broken model would skip the transfer (the etag still matches).
    void reDownloadModel(const QString &modelId);

    void start();
    void stop();
    void restart();

    bool launchSettingsChanged() const;

    QString outputTail() const { return m_outputTail; }

signals:
    void stateChanged(LlamaServer::State state);
    void outputAppended(const QString &text);
    void outputReset();
    void modelsUpdated(const QList<ServerModel> &models);
    // A load/unload/remove request failed (transport or server error).
    void modelActionFailed(const QString &modelId, const QString &error);
    // The download of downloadingModel(): started, byte progress (total 0 when unknown), terminal report.
    void downloadStarted(const QString &modelId);
    void downloadProgress(qint64 done, qint64 total);
    void downloadFinished(bool success, const QString &message);

private:
    struct LaunchConfig
    {
        QString binaryPath;
        QString host;
        int port = 0;
        QString modelsDir;
        QString extraArguments;
        QString apiKey;
        QString hfToken;

        bool operator==(const LaunchConfig &other) const
        {
            return binaryPath == other.binaryPath && host == other.host
                   && port == other.port && modelsDir == other.modelsDir
                   && extraArguments == other.extraArguments
                   && apiKey == other.apiKey && hfToken == other.hfToken;
        }
    };
    LaunchConfig currentConfig() const;

    void setState(State state, const QString &errorMessage = {});
    void startHealthTimer();
    void stopHealthTimer();
    void probeHealth();
    void openSseStream();
    void closeSseStream();
    void onSseData(const QByteArray &chunk);
    void handleSseEvent(const ModelSseEvent &event);
    void finishDownload(bool success, const QString &message);
    void sendModelRequest(const QString &modelId, QNetworkAccessManager::Operation op,
                          const QUrl &url, const QByteArray &body,
                          std::function<void()> onSuccess = {});
    void checkDownloadStatus(); // the /models poll when /models/sse is unavailable
    void inspectDownloadStatus(); // against the fresh listing
    void onProcessFinished();
    void appendOutput(const QString &text);
    void resetOutput();

    State m_state = State::Stopped;
    QString m_errorMessage;
    QString m_binaryPath;
    LaunchConfig m_activeConfig;
    QString m_outputTail;

    Utils::Process *m_process = nullptr;
    QNetworkAccessManager *m_network = nullptr;
    QNetworkReply *m_healthReply = nullptr;
    QNetworkReply *m_modelReply = nullptr;
    QNetworkReply *m_actionReply = nullptr;
    QNetworkReply *m_sseReply = nullptr;
    QTimer *m_healthTimer = nullptr;
    QTimer *m_startTimeoutTimer = nullptr;
    QTimer *m_downloadWatchTimer = nullptr;
    bool m_stopping = false;
    QList<ServerModel> m_models;
    bool m_downloading = false;
    QString m_downloadingModel;
    QStringList m_downloadUrls; // the files of the running download (progress events), for the integrity check
    // The download's task, registered with Core::ProgressManager (ShowInApplicationIcon:
    // the OS taskbar/Dock shows the progress); null when no download is running.
    std::unique_ptr<QFutureInterface<void>> m_downloadFuture;
    QString m_sseBuffer;
    bool m_sseAvailable = true; // the last /models/sse open succeeded
};

LlamaServer &server();

} // namespace LlamaCpp
