#pragma once

#include <QAtomicInt>
#include <QByteArray>
#include <QHash>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QSemaphore>
#include <QString>
#include <QWaitCondition>

#include <functional>
#include <queue>

extern "C" {
#include <quickjs.h>
}

class QObject;
class QThread;

namespace LlamaCpp {

// Runs the mermaid.js bundle in QuickJS with a DOM shim to render diagrams to SVG;
// text measurement is bridged to Qt. QuickJS is not thread-safe, so work runs on a worker thread.
class MermaidEngine
{
public:
    static MermaidEngine *instance();

    // Synchronously renders \a source (a ```mermaid block body) to SVG; blocks until the worker
    // is done (use renderAsync() from the GUI thread). Returns empty (and logs) if invalid or on timeout.
    QByteArray render(const QString &source, const QString &theme);

    // Asynchronous counterpart of render(): \a callback runs on \a context's thread (queued, never
    // inline) with the SVG, or empty if invalid or on timeout. If \a context dies first, it is skipped.
    void renderAsync(const QString &source, const QString &theme, QObject *context,
                     const std::function<void(const QByteArray &svg)> &callback);

    // Starts the worker thread and evaluates the mermaid bundle in the
    // background. Cheap and idempotent; call it at plugin startup so the
    // one-time initialization cost is paid off the critical path.
    void warmUp();

    bool isInitialized() const;

private:
    MermaidEngine();
    ~MermaidEngine();

    // Runs on the worker thread: evaluates the bundle, then services the
    // render job queue until the engine is destroyed.
    void workerMain();
    // Worker-thread only: renders one diagram (bundle already evaluated).
    QByteArray workerRender(const QString &source, const QString &theme);

    // Worker-thread only.
    bool ensureInitialized();
    void deinit();

    struct RenderJob
    {
        QString source;
        QString theme;
        QByteArray result;
        QSemaphore done;      // released by the worker once result is filled
        QSemaphore consumed;  // released by the reader (skipped on timeout)
        // Async jobs: the worker posts the callback to the app object; it runs only if \a context
        // is still alive. The QPointer guard is checked on the GUI thread only, so it cannot race.
        bool async = false;
        QPointer<QObject> context;
        std::function<void(const QByteArray &svg)> callback;
    };

    QThread *m_worker = nullptr;
    QMutex m_mutex;   // guards m_jobs, m_cache, m_quit
    QWaitCondition m_jobAvailable;
    std::queue<RenderJob *> m_jobs;
    bool m_quit = false;
    QAtomicInt m_ready = 0;  // bundle evaluated (worker thread)
    JSRuntime *m_rt = nullptr;
    JSContext *m_ctx = nullptr;
    QHash<QString, QByteArray> m_cache;  // md5(source + '\0' + theme) -> svg
    int m_nextDiagramId = 0;
};

#ifdef WITH_TESTS
namespace Internal {
// Test object for the "Qt Creator -test llamacpp" run; see
// tools/mermaidengine_test.cpp.
QObject *createMermaidEngineTest();
} // namespace Internal
#endif // WITH_TESTS

} // namespace LlamaCpp
