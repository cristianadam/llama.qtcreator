#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QFileInfo>
#include <QLayout>
#include <QFile>
#include <QImage>
#include <QList>
#include <QMenu>
#include <QMovie>
#include <QPainter>
#include <QRectF>
#include <QResizeEvent>
#include <QSvgRenderer>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QToolTip>
#include <QWheelEvent>

#include <algorithm>

#include <coreplugin/editormanager/editormanager.h>
#include <repository.h>
#include <utils/theme/theme.h>

#include <texteditor/fontsettings.h>

#include "llamamarkdownwidget.h"
#include "llamasettings.h"
#include "llamaspinner.h"
#include "llamatheme.h"
#include "llamatr.h"

using namespace TextEditor;
using namespace Utils;

namespace LlamaCpp {

namespace {
// The editor's font, scaled by the chat font zoom; it is the code font and
// its size drives the prose font so both match the user's code.
QFont editorFont()
{
    QFont font = globalFontSettings().data().font();
    const int zoom = settings().chatFontZoom();
    if (zoom != 100)
        font.setPointSizeF(font.pointSizeF() * zoom / 100.0);
    return font;
}
} // namespace

class HoverFilter : public QObject
{
    Q_OBJECT
public:
    explicit HoverFilter(QObject *parent = nullptr)
        : QObject(parent)
    {}
    bool eventFilter(QObject *obj, QEvent *event)
    {
        if (event->type() == QEvent::MouseMove) {
            QMouseEvent *me = static_cast<QMouseEvent *>(event);
            MarkdownRenderer *te = qobject_cast<MarkdownRenderer *>(obj->parent());
            if (!te)
                return QObject::eventFilter(obj, event);

            QTextCursor cur = te->cursorForPosition(me->pos());
            if (!cur.isNull()) {
                QTextCharFormat fmt = cur.charFormat();
                if (fmt.isAnchor()) {
                    QString url = fmt.anchorHref();
                    emit linkHovered(url);
                    return true; // we handled it
                }
            }
        }
        return QObject::eventFilter(obj, event);
    }

signals:
    void linkHovered(const QString &link);
};

MarkdownLabel::MarkdownLabel(QWidget *parent)
    : MarkdownRenderer(parent)
{
    setTextInteractionFlags(Qt::TextBrowserInteraction);

    setReadOnly(true);
    setOpenLinks(false);

    // Code uses the editor font; prose keeps the default family but is sized
    // to match it.
    const QFont monoFont = editorFont();
    QFont baseFont = QApplication::font();
    baseFont.setPointSizeF(monoFont.pointSizeF());
    setBaseFont(baseFont);
    setMonoFont(monoFont);

    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    // Align content to the top so that when the label is taller than the
    // document (due to heightAdjustment / contentsMargins) the extra space
    // appears at the bottom, not split asymmetrically.
    setAlignment(Qt::AlignTop);

    // No heightForWidth: it is queried at construction before the document
    // reflows. Heights are managed explicitly (updateFixedHeight()).
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    // Any change to the document that can change its height must invalidate
    // the height caches of the surrounding layouts; see notifyGeometryChanged().
    connect(document(), &QTextDocument::contentsChanged, this, &MarkdownLabel::notifyGeometryChanged);
    // documentSizeChanged() (Qt 6 has no layoutChanged()) fires on every
    // re-layout, including <details> toggling (no contentsChanged() there).
    connect(document()->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged, this,
            &MarkdownLabel::notifyGeometryChanged);

    viewport()->setMouseTracking(true);

    HoverFilter *hoverFilter = new HoverFilter(this);
    viewport()->installEventFilter(hoverFilter);

    // All labels share the single spinner movie (created once, on first
    // use - see sharedSpinnerMovie()): a per-label movie would render the
    // frames once per label per tick.
    setMovie(sharedSpinnerMovie());

    connect(hoverFilter, &HoverFilter::linkHovered, this, [](const QString &link) {
        const int idx = link.indexOf(':');
        const QString command = link.left(idx);

        if (command == "details-toggle")
            QToolTip::showText(QCursor::pos(), Tr::tr(
                "Toggle the details of the tool usage. Ctrl+click (Cmd on macOS) on the "
                "content collapses the block."));
        else
            QToolTip::showText(QCursor::pos(), link);
    });

    connect(this, &MarkdownRenderer::anchorClicked, this, [this](const QUrl &url) {
        const QString link = url.toString();
        const int idx = link.indexOf(':');
        const QString command = link.left(idx);

        if (command != "details-toggle") {
            if (url.isLocalFile())
                Core::EditorManager::openEditor(FilePath::fromUrl(url));
            else
                QDesktopServices::openUrl(url);
        }
    });

    connect(this, &MarkdownRenderer::copyClicked, this, &MarkdownLabel::copyToClipboard);
}

void MarkdownLabel::setMarkdown(const QString &markdown, bool completed)
{
    // We don't want something faster than 30fps, which would cause UI freezes
    if (m_markdownConversionTimer.isValid() && m_markdownConversionTimer.elapsed() < 33)
        return;

    m_markdownConversionTimer.start();
    auto guard = qScopeGuard([this] { m_markdownConversionTimer.restart(); });

    // Make sure the widget's minimum width is large enough for the
    // longest line in the markdown.
    adjustMinimumWidth(markdown);

    updateColorPalette();

    feed(markdown.toUtf8());
    if (completed)
        finish();

    // Never lay the document out at width 0: the widget is usually not
    // shown yet when this first runs, and a zero text width produces
    // degenerate line wrapping (wildly wrong document height).
    const int vw = viewport()->width();
    if (vw > 0)
        document()->setTextWidth(vw);
    notifyGeometryChanged();
}

void MarkdownLabel::resizeEvent(QResizeEvent *event)
{
    MarkdownRenderer::resizeEvent(event);          // keep normal behaviour
    if (viewport()->width() > 0)
        document()->setTextWidth(viewport()->width()); // re-wrap at new width
    // SVG images were rasterized at the old text width; re-serve them so
    // they track the new column width (loadResource() is not called again
    // for URLs the document has already fetched).
    refreshSvgResources();
    // Re-serve raster images too: they may have first loaded while hidden
    // (200 px floor) and would stay small after the window grows.
    refreshDisplayImages();
    notifyGeometryChanged();                       // notify layout
}

void MarkdownLabel::notifyGeometryChanged()
{
    // Invalidate the height-for-width cache of this widget and every ancestor
    // layout: Qt 6.11 caches HFW results and updateGeometry() does not clear them.
    updateGeometry();
    for (QWidget *p = parentWidget(); p && p->layout(); p = p->parentWidget()) {
        p->layout()->invalidate();
        p->updateGeometry();
    }
}

void MarkdownLabel::wheelEvent(QWheelEvent *event)
{
    // Ignore so the event reaches the conversation view, which owns scrolling:
    // QAbstractScrollArea forwards it to the scroll bars, which stay active even when hidden.
    event->ignore();
}

int MarkdownLabel::heightForWidth(int w) const
{
    // HFW is disabled but the layout may still query it: report the height at
    // the current text width without reflowing (reflowing gave bad results).
    Q_UNUSED(w)
    return qRound(document()->size().height() + m_heightAdjustment);
}

void MarkdownLabel::invalidate()
{
    m_markdownConversionTimer.invalidate();
}

QSize MarkdownLabel::sizeHint() const
{
    int w = width();
    if (w <= 0 && parentWidget())
        w = parentWidget()->width();
    if (w <= 0)
        w = 400;
    return QSize(w, qRound(document()->size().height() + m_heightAdjustment));
}

void MarkdownLabel::setMovie(QMovie *movie)
{
    if (m_spinner == movie)
        return;

    if (m_spinner)
        disconnect(m_spinner, &QMovie::frameChanged, this, &MarkdownLabel::onSpinnerFrameChanged);

    m_spinner = movie;

    if (m_spinner) {
        connect(m_spinner,
                &QMovie::frameChanged,
                this,
                &MarkdownLabel::onSpinnerFrameChanged,
                Qt::QueuedConnection);
        // make sure the movie is started - it will also be started lazily
        // the first time loadResource() is called.
        if (m_spinner->state() != QMovie::Running)
            m_spinner->start();
    }
}

QVariant MarkdownLabel::loadResource(int type, const QUrl &name)
{
    if (type == QTextDocument::ImageResource && name.scheme() == QLatin1String("spinner")) {
        if (!m_spinner) {
            qWarning() << "MarkdownLabel: no movie set for spinner resource";
            return QVariant();
        }

        m_spinnerUrls.insert(name);

        // The movie already keeps the correct device pixel ratio.
        QImage frame = m_spinner->currentImage();
        if (frame.isNull()) {
            // The movie may not have produced a frame yet - force an update.
            m_spinner->jumpToNextFrame();
            frame = m_spinner->currentImage();
        }

        // Return a QImage - the layout will paint it directly.
        return frame;
    }

    if (type == QTextDocument::ImageResource && name.scheme() == QLatin1String("llamasvg")) {
        m_svgUrls.insert(name);
        return renderSvgResource(name);
    }

    if (type == QTextDocument::ImageResource
        && (name.scheme() == QLatin1String("data")
            || name.isLocalFile() || name.scheme().isEmpty())) {
        const QVariant image = displayImageForUrl(name);
        if (image.isValid())
            m_displayImageUrls.insert(name);
        return image;
    }

    // Default handling for everything else (e.g. normal file URLs).
    return MarkdownRenderer::loadResource(type, name);
}

QVariant MarkdownLabel::displayImageForUrl(const QUrl &name)
{
    // Scaled to the document width, rasterized at device resolution (floor 2x):
    // loadResource() is often first called while hidden (DPR == 1); cached until resize.
    const auto scale = [this](const QImage &image) {
        return MarkdownRenderer::scaledImageForDisplay(image,
                                                       qMax(document()->textWidth(), 200.0),
                                                       qMax(devicePixelRatioF(), 2.0));
    };

    if (name.scheme() == QLatin1String("data")) {
        // "data:<mime>;base64,<payload>" - image attachments of tool
        // results (read_file on an image file), shown in the expanded tool
        // call.
        const QString payload = name.toString().section(QLatin1Char(','), 1);
        return scale(QImage::fromData(QByteArray::fromBase64(payload.toUtf8())));
    }

    // Local image files (markdown ![](x.webp), <img src="x.png">). A
    // relative path resolves against the working directory (Qt's default
    // for file-less documents).
    const QString path = name.isRelative() ? QFileInfo(name.toString()).absoluteFilePath()
                                           : name.toLocalFile();
    if (!QFile::exists(path))
        return {}; // missing file: no image
    const QImage image(path);
    if (image.isNull())
        return {}; // undecodable file: no image
    return scale(image);
}

void MarkdownLabel::refreshDisplayImages()
{
    if (m_displayImageUrls.isEmpty())
        return;
    for (const QUrl &url : m_displayImageUrls)
        document()->addResource(QTextDocument::ImageResource, url, displayImageForUrl(url));
}

QVariant MarkdownLabel::renderSvgResource(const QUrl &name)
{
    const QByteArray svg = svgContentForUrl(name);
    QSvgRenderer renderer(svg);
    if (!renderer.isValid())
        return {};

    // Render at the document's text width so the drawing fills the chat
    // column; smaller SVGs keep their native size (no up-scaling).
    double width = document()->textWidth();
    if (width <= 0)
        width = 600;
    double w = 0, h = 0;
    if (renderer.isValid()) {
        // Mermaid's root has width="100%" and no height, so defaultSize() is
        // unreliable (0x0/Wx0); fall back to the viewBox for the size.
        const QSizeF defaultSize = renderer.defaultSize();
        w = defaultSize.width();
        h = defaultSize.height();
        if (w <= 0 || h <= 0) {
            const QRectF viewBox = renderer.viewBoxF();
            if (viewBox.width() > 0 && viewBox.height() > 0) {
                w = viewBox.width();
                h = viewBox.height();
            }
        }
    }
    if (w <= 0)
        w = width;
    if (h <= 0)
        h = w * 0.6;
    const double scale = qMin(1.0, width / w);
    w *= scale;
    h *= scale;
    constexpr double kMaxHeight = 600.0; // keep tall drawings from dominating the chat
    if (h > kMaxHeight) {
        const double factor = kMaxHeight / h;
        w *= factor;
        h *= factor;
    }

    // Render at device resolution (floor 2x): loadResource() is often first
    // called while hidden (DPR == 1), and the raster is cached until the next resize.
    const qreal dpr = qMax(devicePixelRatioF(), 2.0);
    QImage image(QSize(qCeil(w * dpr), qCeil(h * dpr)), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent); // QImage(size, format) leaves pixels uninitialized;
                                 // QSvgRenderer draws over them without clearing
    image.setDevicePixelRatio(dpr);
    QPainter painter(&image);
    renderer.render(&painter, QRectF(0, 0, w, h));
    return image;
}

void MarkdownLabel::refreshSvgResources()
{
    if (m_svgUrls.isEmpty())
        return;
    for (const QUrl &url : m_svgUrls)
        document()->addResource(QTextDocument::ImageResource, url, renderSvgResource(url));
}

void MarkdownLabel::onSpinnerFrameChanged(int)
{
    // The movie is shared by every label and ticks even when this document
    // shows no spinner: skip the (queued) frame update in that case instead
    // of repainting the whole message every 33 ms for nothing.
    if (m_spinnerUrls.isEmpty())
        return;

    const QImage frame = m_spinner->currentImage();
    for (const QUrl &url : m_spinnerUrls)
        document()->addResource(QTextDocument::ImageResource, url, frame);

    viewport()->update();
}

void MarkdownLabel::adjustMinimumWidth(const QString &markdown)
{
    const QStringList lines = markdown.split('\n');
    const QString longestLine = *std::ranges::max_element(lines, std::less{}, &QString::length);
    QFontMetrics fm(font());
    const int longestLineWidth = fm.horizontalAdvance(longestLine) + 20;

    if (minimumWidth() == 0 || (lines.size() < 5 && minimumWidth() < longestLineWidth))
        setMinimumWidth(qMin(longestLineWidth, 600));
}

int MarkdownLabel::commonPrefixLength(const QList<QByteArray> &a, const QList<QByteArray> &b) const
{
    const int n = std::min(a.size(), b.size());
    int i = 0;
    while (i < n && a[i] == b[i])
        ++i;
    return i;
}

void MarkdownLabel::updateColorPalette()
{
    QHash<MarkdownRenderer::ColorRole, QColor> newPalette;

    // Text & Links
    newPalette[MarkdownRenderer::TextForeground] = creatorColor(Theme::Token_Text_Default);
    newPalette[MarkdownRenderer::Link] = creatorColor(Theme::Token_Accent_Default);

    // Blockquotes & Rules
    newPalette[MarkdownRenderer::BlockquoteLine] = creatorColor(Theme::Token_Foreground_Muted);
    newPalette[MarkdownRenderer::BlockquoteText] = creatorColor(Theme::Token_Text_Muted);
    newPalette[MarkdownRenderer::HorizontalRuler] = creatorColor(Theme::Token_Foreground_Muted);

    // Tables
    newPalette[MarkdownRenderer::TableBorder] = creatorColor(Theme::Token_Foreground_Muted);
    newPalette[MarkdownRenderer::TableOddRow] = creatorColor(Theme::Token_Background_Muted);
    newPalette[MarkdownRenderer::TableEvenRow] = creatorColor(Theme::Token_Background_Default);

    // Code Blocks
    newPalette[MarkdownRenderer::CodeBlockBackground] = creatorColor(Theme::Token_Background_Muted);
    newPalette[MarkdownRenderer::CodeBlockBorder] = creatorColor(Theme::Token_Foreground_Muted);
    newPalette[MarkdownRenderer::InlineCodeBackground] = creatorColor(
        Theme::Token_Background_Muted);

    // setColorPalette() also applies TextForeground to the document's default
    // text and the widget palette, so the plain text follows the theme.
    setColorPalette(newPalette);
}

void MarkdownLabel::setHeightAdjustment(int newHeightAdjustment)
{
    m_heightAdjustment = newHeightAdjustment;
}

void MarkdownLabel::setContextMenuContributor(std::function<void(QMenu *)> contributor)
{
    m_contextMenuContributor = std::move(contributor);
}

void MarkdownLabel::contextMenuEvent(QContextMenuEvent *event)
{
    QMenu *menu = createStandardContextMenu();
    if (m_contextMenuContributor)
        m_contextMenuContributor(menu);
    event->accept();
    menu->exec(event->globalPos());
    menu->deleteLater();
}

} // namespace LlamaCpp

#include "llamamarkdownwidget.moc"
