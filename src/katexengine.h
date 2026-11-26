#pragma once

#include <QAtomicInt>
#include <QByteArray>
#include <QHash>
#include <QMutex>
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

// Runs KaTeX (katex.min.js) in QuickJS and flattens its HTML output to SVG;
// text measurement is bridged to Qt so glyph widths use the real KaTeX fonts. QuickJS is not thread-safe, so work runs on a worker thread.
class KaTeXEngine
{
public:
    static KaTeXEngine *instance();

    struct Rendered
    {
        QByteArray svg;     // empty when the math is invalid
        double width = 0;   // px
        double height = 0;  // px
        double baseline = 0; // px from the top of the image to the math baseline
    };

    // Synchronously renders \a source (LaTeX from a $...$ or $$...$$ span) to SVG, blocking until the worker
    // is done. \a display/\a color/\a fontSize match the surrounding text; returns empty (and logs) on invalid/timeout.
    Rendered render(const QString &source, bool display, const QString &color, int fontSize);

    // Starts the worker thread and evaluates the bundles in the background.
    // Cheap and idempotent; call it at plugin startup so the one-time
    // initialization cost is paid off the critical path.
    void warmUp();

    bool isInitialized() const;

private:
    KaTeXEngine();
    ~KaTeXEngine();

    // Runs on the worker thread: evaluates the bundles, then services the
    // render job queue until the engine is destroyed.
    void workerMain();
    // Worker-thread only: renders one formula (bundles already evaluated).
    Rendered workerRender(const QString &source, bool display, const QString &color, int fontSize);

    // Worker-thread only.
    bool ensureInitialized();
    void deinit();

    // GUI-thread only (QFontDatabase): registers the bundled KaTeX font
    // faces as application fonts. Idempotent; called from warmUp() and
    // render() so the faces are available no matter which one ran first.
    void registerFonts();

    struct RenderJob
    {
        QString source;
        bool display = false;
        QString color;
        int fontSize = 0;
        Rendered result;
        QSemaphore done;      // released by the worker once result is filled
        QSemaphore consumed;  // released by the reader (skipped on timeout)
    };

    QThread *m_worker = nullptr;
    QMutex m_mutex;   // guards m_jobs, m_cache, m_quit
    QWaitCondition m_jobAvailable;
    std::queue<RenderJob *> m_jobs;
    bool m_quit = false;
    QAtomicInt m_ready = 0;  // bundles evaluated (worker thread)
    JSRuntime *m_rt = nullptr;
    JSContext *m_ctx = nullptr;
    bool m_fontsRegistered = false;  // GUI thread
    QHash<QString, Rendered> m_cache;
};

#ifdef WITH_TESTS
namespace Internal {
// Test object for the "Qt Creator -test llamacpp" run; see
// tools/katexengine_test.cpp.
QObject *createKaTeXEngineTest();
} // namespace Internal
#endif // WITH_TESTS

} // namespace LlamaCpp
