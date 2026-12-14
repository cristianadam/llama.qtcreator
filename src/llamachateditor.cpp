#include <coreplugin/actionmanager/actionmanager.h>
#include <coreplugin/coreconstants.h>
#include <coreplugin/documentmanager.h>
#include <coreplugin/editormanager/documentmodel.h>
#include <coreplugin/editormanager/ieditorfactory.h>
#include <coreplugin/find/findplugin.h>
#include <coreplugin/find/highlightscrollbarcontroller.h>
#include <coreplugin/find/ifindsupport.h>
#include <coreplugin/findplaceholder.h>
#include <coreplugin/icore.h>
#include <projectexplorer/project.h>
#include <projectexplorer/projectmanager.h>

#include <utils/action.h>
#include <utils/aggregate.h>
#include <utils/dropsupport.h>
#include <utils/fadingindicator.h>
#include <utils/fsengine/fileiconprovider.h>
#include <utils/icon.h>
#include <utils/id.h>
#include <utils/mimeutils.h>
#include <utils/theme/theme.h>
#include <utils/utilsicons.h>
#include <utils/widgets.h>

#include <texteditor/fontsettings.h>
#include <texteditor/textdocument.h>
#include <texteditor/texteditor.h>

#include <QApplication>
#include <QCoreApplication>
#include <QAction>
#include <QElapsedTimer>
#include <limits>
#include <QDir>
#include <QDialog>
#include <QDropEvent>
#include <QFileDialog>
#include <QFile>
#include <QFormLayout>
#include <QFrame>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHash>
#include <QActionGroup>
#include <QHBoxLayout>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QKeySequence>
#include <QKeyEvent>
#include <QMessageBox>
#include <QPainter>
#include <QPoint>
#include <QPointer>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QRect>
#include <QScreen>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QSignalBlocker>
#include <QSyntaxHighlighter>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWindow>

#include "llamachateditor.h"
#include "llamachatinput.h"
#include "llamachatmanager.h"
#include "llamachatmessage.h"
#include "llamamarkdownwidget.h"
#include "llamastorage.h"
#include "llamaconstants.h"
#include "llamaicons.h"
#include "llamaserver.h"
#include "llamasettings.h"
#include "llamasyntaxhighlighter.h"
#include "llamatheme.h"
#include "llamatr.h"

#include "tools/tool_utils.h"

using namespace TextEditor;
using namespace Core;
using namespace Utils;

namespace LlamaCpp {

// Disables Save As: conversations are exported from the "llama.cpp Conversations" view.
class ChatDocument : public TextDocument
{
public:
    explicit ChatDocument(Utils::Id id = Utils::Id())
        : TextDocument(id)
    {
    }
    bool isSaveAsAllowed() const override { return false; }
};

namespace {

// The live t/s ratio is unstable in the first chunks (predicted_ms covers
// only the fast first tokens), so wait for a small sample before showing it.
constexpr int kMinTokensForSpeed = 10;

// The status bar's model combo: size to the current entry only, not the
// widest list entry.
class ModelComboBox : public QComboBox
{
public:
    explicit ModelComboBox(QWidget *parent = nullptr)
        : QComboBox(parent)
    {
        // setCurrentIndex() does not post a geometry update, so the layout
        // would keep the previous entry's width otherwise.
        connect(this, qOverload<int>(&QComboBox::currentIndexChanged), this,
                [this](int) { updateGeometry(); });
    }

    QSize sizeHint() const override { return sizeForCurrentText(); }
    QSize minimumSizeHint() const override { return sizeForCurrentText(); }

private:
    // QComboBox computes both hints from the widest entry, and the layout
    // never shrinks below minimumSizeHint - so override both.
    QSize sizeForCurrentText() const
    {
        const QSize base = QComboBox::sizeHint();
        QStyleOptionComboBox opt;
        initStyleOption(&opt);
        const QFontMetrics fm = fontMetrics();
        const int textWidth = fm.boundingRect(currentText()).width();
        const int width = style()->sizeFromContents(QStyle::CT_ComboBox, &opt,
                                                    QSize(textWidth, base.height()),
                                                    this).width();
        return QSize(width, base.height());
    }
};

// Backs "Human Editor" documents with a throw-away temp file so the text
// editor treats them as saveable (a file-less document would show "Save As").
QString humanEditorFilePath(const QString &uniqueId)
{
    static QString dirPath;
    if (dirPath.isEmpty()) {
        dirPath = QDir::tempPath() + QStringLiteral("/llama-cpp-chat");
        QDir().mkpath(dirPath);
    }
    const QString path = dirPath + QStringLiteral("/") + uniqueId + QStringLiteral(".md");
    // Create the (empty) file so the document sees a writable path; a
    // non-existent file is treated as read-only.  The real content is set via
    // setContents(); this file is only a throw-away backing store.
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        file.close();
    return path;
}

// Throw-away path (conversation title + ".llama") used only to resolve the llama icon.
FilePath chatDocumentFilePath(const QString &convName)
{
    static const QString dirPath = [] {
        const QString dir = QDir::tempPath() + QStringLiteral("/llama-cpp-chat");
        QDir().mkpath(dir);
        return dir;
    }();
    // Sanitize for use as a file name
    QString safeName = convName;
    safeName.replace(QRegularExpression(QStringLiteral("[\\/:*?\"<>|]")), QStringLiteral("_"));
    if (safeName.isEmpty())
        safeName = QStringLiteral("conversation");
    const QString file = dirPath + QStringLiteral("/") + safeName + QStringLiteral(".llama");
    // Create the file so the document is not seen as read-only (lock icon)
    QFile f(file);
    if (!f.exists() && f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        f.close();
    return FilePath::fromString(file);
}

// Escapes the HTML metacharacters so a value (a model id or a directory that
// may contain '&', '<' or '>') can be embedded in the welcome screen's
// rich-text label without being interpreted as markup.
QString escapeHtml(const QString &text)
{
    QString result = text;
    result.replace(QLatin1String("&"), QLatin1String("&amp;"));
    result.replace(QLatin1String("<"), QLatin1String("&lt;"));
    result.replace(QLatin1String(">"), QLatin1String("&gt;"));
    result.replace(QLatin1Char('"'), QLatin1String("&quot;"));
    return result;
}

//! Highlights the chat templates in the model details dialog with the
//! editor's "Jinja" definition (the engine the chat Markdown uses for code blocks).
class JinjaHighlighter : public QSyntaxHighlighter
{
    Q_OBJECT
public:
    explicit JinjaHighlighter(QTextDocument *document);

protected:
    void highlightBlock(const QString &text) override;

private:
    SyntaxHighlighter m_engine;
    QTextCharFormat m_defaultFormat;
};

JinjaHighlighter::JinjaHighlighter(QTextDocument *document)
    : QSyntaxHighlighter(document)
{
    m_engine.setDefinition(syntaxDefinitionForName(QStringLiteral("Jinja")));
    m_defaultFormat =
            TextEditor::globalFontSettings().data().toTextCharFormat(TextEditor::C_TEXT);
}

void JinjaHighlighter::highlightBlock(const QString &text)
{
    // The engine carries inter-line state (e.g. an unterminated string).
    // Reset it at the start of the document so re-highlighting fresh
    // content does not continue a state from the previous content.
    if (currentBlock().blockNumber() == 0)
        m_engine.resetState();

    QVector<HighlightFragment> fragments;
    m_engine.highlight(text, m_defaultFormat, fragments);
    int position = 0;
    for (const HighlightFragment &fragment : fragments) {
        setFormat(position, fragment.text.length(), fragment.format);
        position += fragment.text.length();
    }
}

// Display name of a thinking level: known levels get a friendly name, unknown
// ones are shown as-is (capitalised); "default" means no override.
QString thinkingLevelDisplay(const QString &level)
{
    static const QHash<QString, QString> names{
        {QStringLiteral("default"), Tr::tr("Default")},
        {QStringLiteral("off"), Tr::tr("Off")},
        {QStringLiteral("none"), Tr::tr("Off")},
        {QStringLiteral("minimal"), Tr::tr("Minimal")},
        {QStringLiteral("low"), Tr::tr("Low")},
        {QStringLiteral("medium"), Tr::tr("Medium")},
        {QStringLiteral("high"), Tr::tr("High")},
        {QStringLiteral("xhigh"), Tr::tr("Extra High")},
        {QStringLiteral("max"), Tr::tr("Max")},
    };
    const auto it = names.constFind(level);
    if (it != names.constEnd())
        return it.value();
    if (level.isEmpty())
        return Tr::tr("Default");
    QString display = level;
    display[0] = display[0].toUpper();
    return display;
}

// Renders a lucide glyph as a pixmap: a styled QToolButton draws its rich
// text verbatim. Uses the Normal color group so the disabled gray is not baked in.
QIcon lucideGlyphIcon(QLatin1Char glyph, QWidget *button)
{
    // The button may not have a window (yet); fall back to the primary
    // screen's ratio rather than 1 so the glyph is not blurry on HiDPI.
    const qreal dpr = button->windowHandle()
                          ? button->windowHandle()->devicePixelRatio()
                          : (qApp->primaryScreen()
                                 ? qApp->primaryScreen()->devicePixelRatio()
                                 : 1.0);

    // Match the icon to the button's text line height.
    const int logicalSize = qMax(1, QFontMetrics(button->font()).height()) * dpr;
    const int physicalSize = logicalSize * dpr;
    QFont font = button->font();
    font.setFamily(QStringLiteral("lucideicons_outline"));
    font.setPixelSize(logicalSize);
    QPixmap pixmap(physicalSize, physicalSize);
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    painter.setFont(font);
    painter.setPen(button->palette().color(QPalette::Normal, QPalette::WindowText));
    painter.drawText(QRectF(0, 0, logicalSize, logicalSize), Qt::AlignCenter, QString(glyph));
    return QIcon(pixmap);
}

// Builds "glyph + text" rich text for a status-bar label; the rich text
// inherits the label's font and colour, so it follows theme and font zoom.
QString lucideGlyphLabelText(const QWidget *label, QLatin1Char glyph, const QString &text)
{
    const int px = qMax(1, QFontMetrics(label->font()).height());
    return QStringLiteral(
                 "<span style=\"font-family: lucideicons_outline; font-size:%1px\">%2</span> %3")
        .arg(px)
        .arg(QString(glyph))
        .arg(text);
}

static QString formatDurationMs(qint64 ms)
{
    if (ms < 60'000)
        return QString::number(ms / 1000.0, 'f', 1) + QLatin1String(" s");
    const qint64 totalSecs = ms / 1000;
    const int hours = int(totalSecs / 3600);
    const int minutes = int((totalSecs % 3600) / 60);
    const int seconds = int(totalSecs % 60);
    if (hours > 0)
        return QStringLiteral("%1h %2m").arg(hours).arg(minutes);
    if (seconds > 0)
        return QStringLiteral("%1m %2s").arg(minutes).arg(seconds);
    return QStringLiteral("%1m").arg(minutes);
}

// A human-readable name of a model load stage (the server's stage ids).
QString loadStageName(const QString &stage)
{
    if (stage == QLatin1String("text_model"))
        return Tr::tr("model");
    if (stage == QLatin1String("mmproj_model"))
        return Tr::tr("multimodal projector");
    if (stage == QLatin1String("spec_model"))
        return Tr::tr("draft model");
    return stage;
}

// How long a progress event stays the "live story" of the progress label.
constexpr qint64 kProgressFreshnessMs = 3000;
// Hide the label after this long without any progress event: the load is
// stalled or the feed died (loads emit events at least every 200 ms).
constexpr qint64 kProgressStaleMs = 5 * 60 * 1000;

} // namespace

// Scroll-bar marker category for the search results (see
// ChatEditorFindSupport::updateScrollMarkers()).
static const Utils::Id kChatFindScrollMarkerCategory("LlamaChat.FindMarkers");

// The Core::IFindSupport backing the in-chat "Find" bar.
class ChatEditorFindSupport : public Core::IFindSupport
{
public:
    explicit ChatEditorFindSupport(ChatEditor *editor)
        : m_editor(editor)
    {
        // Scroll-bar markers for the matches, like the text editor's: the
        // controller paints an overlay over the scroll bar's groove.
        m_scrollMarkers = new Core::HighlightScrollBarController;
        m_scrollMarkers->setScrollArea(m_editor->scrollArea());
        m_scrollMarkers->setVisibleRange(m_editor->scrollArea()->viewport()->height());
        // Scrolling does not invalidate the overlay, so re-adding the markers
        // on every value change schedules its re-paint (see updateScrollMarkers()).
        connect(m_editor->scrollArea()->verticalScrollBar(), &QScrollBar::valueChanged,
                this, [this](int) { updateScrollMarkers(); });
    }

    ~ChatEditorFindSupport() override { delete m_scrollMarkers; }

    bool supportsReplace() const override { return false; }

    Utils::FindFlags supportedFindFlags() const override
    {
        return Utils::FindBackward | Utils::FindCaseSensitively
               | Utils::FindWholeWords | Utils::FindRegularExpression;
    }

    void resetIncrementalSearch() override { m_incrementalStart = {nullptr, 0}; }

    void highlightAll(const QString &txt, Utils::FindFlags findFlags) override
    {
        if (txt.isEmpty()) {
            clearHighlights();
            return;
        }
        m_lastFindText = txt;
        m_lastFindFlags = findFlags;
        // Keep the current match if it still matches the (re)searched text;
        // this only (re)applies the highlights, it does not scroll.
        const Match previous = currentMatch();
        m_matches = collectMatches(txt, findFlags);
        m_currentMatch = indexOfMatch(m_matches, previous);
        applyHighlights();
        updateScrollMarkers();
    }

    void clearHighlights() override
    {
        m_lastFindText.clear();
        m_matches.clear();
        m_currentMatch = -1;
        for (ChatMessage *msg : messages())
            if (auto *label = msg->markdownLabel())
                label->setExtraSelections({});
        m_scrollMarkers->removeHighlights(kChatFindScrollMarkerCategory);
    }

    QString currentFindString() const override { return m_lastFindText; }
    QString completedFindString() const override { return {}; }

    Result findIncremental(const QString &txt, Utils::FindFlags findFlags) override
    {
        if (txt.isEmpty()) {
            clearHighlights();
            return NotFound;
        }

        // A fresh search starts from the top of the currently visible message,
        // so the first hit is not scrolled far away from where the user reads.
        if (m_incrementalStart.first == nullptr) {
            if (ChatMessage *msg = topmostVisibleMessage()) {
                auto *label = msg->markdownLabel();
                if (label) {
                    QWidget *viewport = m_editor->scrollArea()->viewport();
                    const int labelTopInViewport = label->mapTo(viewport, QPoint(0, 0)).y();
                    const QPoint visibleTopInLabel(0, qMax(0, -labelTopInViewport));
                    m_incrementalStart = {msg,
                                          label->cursorForPosition(visibleTopInLabel).selectionStart()};
                }
            }
        }

        m_lastFindText = txt;
        m_lastFindFlags = findFlags;
        // Re-collect the matches on every call: the conversation keeps
        // changing underneath an active search (streaming, rebuilds).
        m_matches = collectMatches(txt, findFlags);
        if (m_matches.isEmpty()) {
            m_currentMatch = -1;
            applyHighlights();
            updateScrollMarkers();
            return NotFound;
        }

        // First match at or after the incremental start; when the start
        // message is gone (a rebuild), fall back to the visible area.
        int index = indexOfMatchAtOrAfter(m_incrementalStart.first, m_incrementalStart.second);
        if (index < 0)
            index = firstMatchAtOrAfterViewportTop();
        selectMatch(index);
        return Found;
    }

    Result findStep(const QString &txt, Utils::FindFlags findFlags) override
    {
        if (txt.isEmpty())
            return NotFound;
        m_lastFindText = txt;
        m_lastFindFlags = findFlags;

        const Match previous = currentMatch();
        m_matches = collectMatches(txt, findFlags);
        if (m_matches.isEmpty()) {
            m_currentMatch = -1;
            applyHighlights();
            updateScrollMarkers();
            return NotFound;
        }

        const bool backward = findFlags & Utils::FindBackward;
        const int start = indexOfMatch(m_matches, previous);
        int next;
        if (start >= 0) {
            // Step to the next (or previous) match, wrapping around: with at
            // least one match, stepping always finds one.
            next = backward ? (start - 1 + m_matches.size()) % m_matches.size()
                            : (start + 1) % m_matches.size();
            if (backward ? next > start : next < start)
                showWrapIndicator(m_editor->scrollArea()->viewport());
        } else {
            // No current match (a rebuild or text edit dropped it): select the
            // first match at or below the visible area.
            next = firstMatchAtOrAfterViewportTop();
        }
        selectMatch(next);
        return Found;
    }

    //! Re-applies the highlights and scrollbar markers after a message rebuild
    //! while a find is active (the rebuild dropped the extra selections).
    void reapplyHighlights()
    {
        if (m_lastFindText.isEmpty())
            return;
        highlightAll(m_lastFindText, m_lastFindFlags);
    }

    //! Drops the cached matches without clearing the search state: the message
    //! widgets (and the documents the matches point into) are about to be deleted.
    void dropMatches()
    {
        m_matches.clear();
        m_currentMatch = -1;
        m_scrollMarkers->removeHighlights(kChatFindScrollMarkerCategory);
    }

    //! The conversation viewport was resized (the messages re-wrap, which
    //! moves the match positions): refresh the scrollbar markers.
    void viewportResized()
    {
        m_scrollMarkers->setVisibleRange(m_editor->scrollArea()->viewport()->height());
        if (!m_matches.isEmpty())
            updateScrollMarkers();
    }

private:
    //! A single match: the message it is in and the selected cursor. The
    //! message is a QPointer, so a deleted message reads back as null.
    struct Match
    {
        QPointer<ChatMessage> message;
        QTextCursor cursor;
    };

    QList<ChatMessage *> messages() const
    {
        return m_editor->messageWidgets().toList();
    }

    Match currentMatch() const
    {
        return (m_currentMatch >= 0 && m_currentMatch < m_matches.size())
                ? m_matches[m_currentMatch]
                : Match{};
    }

    //! The match's markdown label, or null when the message was deleted.
    MarkdownLabel *labelOf(const Match &match) const
    {
        ChatMessage *msg = match.message;
        return msg ? msg->markdownLabel() : nullptr;
    }

    //! All matches of \a txt in document order (message order, then position
    //! within the message); \a txt must not be empty.
    QVector<Match> collectMatches(const QString &txt, Utils::FindFlags findFlags) const
    {
        QVector<Match> matches;
        const QTextDocument::FindFlags docFlags = toDocFlags(findFlags);
        for (ChatMessage *msg : messages()) {
            if (!msg->isVisible())
                continue;
            auto *label = msg->markdownLabel();
            if (!label)
                continue;
            QTextCursor found = findInLabel(label, txt, 0, findFlags, docFlags);
            while (!found.isNull()) {
                matches.append({msg, found});
                int pos = found.selectionEnd();
                if (found.position() == found.anchor())
                    ++pos; // avoid an infinite loop on a zero-length match
                found = findInLabel(label, txt, pos, findFlags, docFlags);
            }
        }
        return matches;
    }

    //! Index of \a candidate in \a matches (same message and position), or -1;
    //! pointer comparisons only, so a deleted message is simply not found.
    static int indexOfMatch(const QVector<Match> &matches, const Match &candidate)
    {
        if (!candidate.message)
            return -1;
        for (int i = 0; i < matches.size(); ++i)
            if (matches[i].message == candidate.message
                    && matches[i].cursor.selectionStart() == candidate.cursor.selectionStart())
                return i;
        return -1;
    }

    //! Index of the first match at or after (\a startMsg, \a startPos), or
    //! -1 when there is none (or the start message is gone).
    int indexOfMatchAtOrAfter(const ChatMessage *startMsg, int startPos) const
    {
        if (!startMsg)
            return -1;
        const QList<ChatMessage *> allMsgs = messages();
        const int startMsgIdx = allMsgs.indexOf(startMsg);
        if (startMsgIdx < 0)
            return -1;
        QHash<const ChatMessage *, int> msgIndex;
        msgIndex.reserve(allMsgs.size());
        for (int i = 0; i < allMsgs.size(); ++i)
            msgIndex.insert(allMsgs.at(i), i);
        for (int i = 0; i < m_matches.size(); ++i) {
            const int msgIdx = msgIndex.value(m_matches[i].message, -1);
            if (msgIdx > startMsgIdx
                    || (msgIdx == startMsgIdx && m_matches[i].cursor.selectionStart() >= startPos))
                return i;
        }
        return -1;
    }

    //! Index of the first match at or below the top of the visible area, or
    //! 0 (wrap to the top) when all matches are above it.
    int firstMatchAtOrAfterViewportTop() const
    {
        const int viewportTop = m_editor->scrollArea()->verticalScrollBar()->value();
        for (int i = 0; i < m_matches.size(); ++i) {
            if (matchTopInContent(m_matches[i]) >= viewportTop)
                return i;
        }
        return 0;
    }

    //! The match's top edge in pixels from the top of the conversation
    //! content (the scroll area's widget).
    int matchTopInContent(const Match &match) const
    {
        if (auto *label = labelOf(match))
            return label->mapTo(m_editor->messageContainer(), QPoint(0, 0)).y()
                   + label->cursorRect(match.cursor).top();
        return 0;
    }

    //! Selects the \a index-th match: scrolls it into view (centred) and
    //! updates the highlights and the scrollbar markers.
    void selectMatch(int index)
    {
        m_currentMatch = index;
        const Match &match = m_matches[index];
        if (auto *label = labelOf(match)) {
            // Scroll target is in content coordinates (the scrollbar's value),
            // not viewport coordinates: mixing them clamped to 0 above the viewport.
            const QRect selRect = label->cursorRect(match.cursor);
            QScrollBar *vbar = m_editor->scrollArea()->verticalScrollBar();
            const int targetY = matchTopInContent(match) + selRect.height() / 2
                                - vbar->pageStep() / 2; // centre vertically
            vbar->setValue(qBound(0, targetY, vbar->maximum()));
        }
        applyHighlights();
        updateScrollMarkers();
    }

    //! Highlights all matches: the current one in the plain search-result colour,
    //! the others translucent (a cursor selection would not paint without focus).
    void applyHighlights()
    {
        const QColor currentColor = creatorColor(
            Utils::Theme::OutputPanes_SearchResultBackgroundColor);
        QColor otherColor = currentColor;
        otherColor.setAlpha(OtherMatchAlpha);

        QTextCharFormat currentFormat;
        currentFormat.setBackground(currentColor);
        QTextCharFormat otherFormat;
        otherFormat.setBackground(otherColor);

        // m_matches is in document order, so the matches of one message are
        // contiguous.
        int matchIdx = 0;
        for (ChatMessage *msg : messages()) {
            auto *label = msg->markdownLabel();
            if (!label)
                continue;
            QList<QTextEdit::ExtraSelection> selections;
            while (matchIdx < m_matches.size() && m_matches[matchIdx].message == msg) {
                const QTextCharFormat &format =
                    (matchIdx == m_currentMatch) ? currentFormat : otherFormat;
                selections.append({m_matches[matchIdx].cursor, format});
                ++matchIdx;
            }
            label->setExtraSelections(selections);
        }
    }

    //! (Re)adds the scrollbar markers for the current matches; also called
    //! on every scroll, where it only serves to schedule the overlay's re-paint.
    void updateScrollMarkers()
    {
        if (!m_scrollMarkers)
            return;
        m_scrollMarkers->removeHighlights(kChatFindScrollMarkerCategory);
        for (const Match &match : m_matches) {
            auto *label = labelOf(match);
            if (!label)
                continue;
            const int height = qMax(2, label->cursorRect(match.cursor).height());
            m_scrollMarkers->addHighlight(
                {kChatFindScrollMarkerCategory, matchTopInContent(match), height,
                 Theme::TextEditor_SearchResult_ScrollBarColor,
                 Core::Highlight::HighPriority});
        }
    }

    ChatMessage *topmostVisibleMessage()
    {
        QWidget *viewport = m_editor->scrollArea()->viewport();
        const QRect viewportRect = viewport->rect();
        ChatMessage *topmost = nullptr;
        int topmostY = std::numeric_limits<int>::max();
        for (ChatMessage *msg : messages()) {
            auto *label = msg->markdownLabel();
            if (!label)
                continue;
            const QRect labelRect(label->mapTo(viewport, QPoint(0, 0)), label->size());
            if (labelRect.intersects(viewportRect) && labelRect.top() < topmostY) {
                topmostY = labelRect.top();
                topmost = msg;
            }
        }
        return topmost;
    }

    static QRegularExpression searchRegex(const QString &txt, Utils::FindFlags findFlags)
    {
        return QRegularExpression(
            (findFlags & Utils::FindRegularExpression) ? txt : QRegularExpression::escape(txt),
            (findFlags & Utils::FindCaseSensitively) ? QRegularExpression::NoPatternOption
                                                     : QRegularExpression::CaseInsensitiveOption);
    }

    static QTextDocument::FindFlags toDocFlags(Utils::FindFlags findFlags)
    {
        QTextDocument::FindFlags flags;
        if (findFlags & Utils::FindWholeWords)
            flags |= QTextDocument::FindWholeWords;
        return flags;
    }

    QTextCursor findInLabel(const MarkdownLabel *label,
                            const QString &txt,
                            int startPos,
                            Utils::FindFlags findFlags,
                            QTextDocument::FindFlags docFlags) const
    {
        return label->document()->find(searchRegex(txt, findFlags), startPos, docFlags);
    }

    ChatEditor *m_editor;
    QVector<Match> m_matches;
    int m_currentMatch = -1;
    QPair<ChatMessage *, int> m_incrementalStart{nullptr, 0};
    QString m_lastFindText;
    Utils::FindFlags m_lastFindFlags = {};
    Core::HighlightScrollBarController *m_scrollMarkers{nullptr};
    // Alpha of the non-current matches (see applyHighlights()).
    static constexpr int OtherMatchAlpha = 0x55;
};

QSet<ChatEditor *> ChatEditor::s_instances;

ChatEditor::ChatEditor()
    : m_document(new ChatDocument())
{
    s_instances.insert(this);

    // Coalesces rapid font-zoom changes (Ctrl+mouse-wheel notches) into a
    // single re-render; the timer is single-shot and (re)starts on every
    // zoom step, so the conversation only re-renders once the user pauses.
    m_zoomDebounceTimer = new QTimer(this);
    m_zoomDebounceTimer->setSingleShot(true);
    m_zoomDebounceTimer->setInterval(40);
    connect(m_zoomDebounceTimer, &QTimer::timeout, this, &ChatEditor::applyFontZoom);
    setContext(Context(Constants::LLAMACPP_VIEWER_ID));
    setDuplicateSupported(false);

    m_document->setId(Constants::LLAMACPP_VIEWER_ID);
    m_document->setMimeType(Constants::LLAMACPP_CHAT_MIME_TYPE);

    auto widget = new QWidget;

    m_scrollArea = new AutoScrollArea(widget);
    m_scrollArea->setFrameShape(QFrame::NoFrame);
    m_scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    m_messageContainer = new QWidget(m_scrollArea);
    m_messageContainer->setObjectName("LlamaConversationContainer");
    m_messageLayout = new QVBoxLayout(m_messageContainer);
    m_messageLayout->setContentsMargins(0, 0, 0, 0);
    m_messageLayout->setSpacing(0);           // no gap between message rows
    m_messageLayout->setAlignment(Qt::AlignTop);
    m_scrollArea->setWidget(m_messageContainer);
    // Default theme background for the empty space around the bubbles; styled
    // on the scroll area so it cascades to the viewport and container.
    m_scrollArea->setObjectName("LlamaConversationArea");
    m_scrollArea->setStyleSheet(replaceThemeColorNamesWithRGBNames(R"(
        QScrollArea#LlamaConversationArea,
        QScrollArea#LlamaConversationArea > QWidget#qt_scrollarea_viewport,
        QWidget#LlamaConversationContainer {
            background: Token_Background_Default;
        }
    )"));
    // Accept file drops anywhere in the conversation, not just on the input:
    // without this the drop bubbles to the editor manager, which opens the file.
    m_scrollArea->viewport()->setAcceptDrops(true);
    m_messageContainer->setAcceptDrops(true);

    m_input = new ChatInput(widget);
    m_input->setMaximumHeight(80);

    auto layout = new QVBoxLayout;
    layout->setContentsMargins(10, 10, 10, 10);
    layout->addWidget(m_scrollArea);
    layout->addWidget(m_input, 0, Qt::AlignBottom);

    widget->setLayout(layout);
    setWidget(widget);
    // Catch Esc from any widget in the editor (the ChatInput handles it
    // itself when one of its children has focus).
    widget->installEventFilter(this);
    // Ctrl+wheel zooms the font. QScrollArea's own viewport filter runs before
    // ours and consumes it on a scrollable view, so the container is filtered too.
    m_scrollArea->viewport()->installEventFilter(this);
    m_messageContainer->installEventFilter(this);

    // The "You are connected to ..." line in the empty-conversation welcome
    // screen is created once, so keep it in sync when the startup project
    // changes (the welcome widget itself is created once and not rebuilt).
    connect(ProjectExplorer::ProjectManager::instance(),
            &ProjectExplorer::ProjectManager::startupProjectChanged, this,
            [this](ProjectExplorer::Project *) { updateConnectionLabel(); });

    m_statusBar = new Utils::StyledBar;
    auto statusLayout = new QHBoxLayout(m_statusBar);
    statusLayout->setContentsMargins(0, 0, 0, 0);
    // The labels size tightly to their text, so the gap between them must
    // come from the layout spacing rather than per-widget margins.
    statusLayout->setSpacing(
        widget->style()->pixelMetric(QStyle::PM_LayoutHorizontalSpacing));

    // Model selector: lists the models served by the llama.cpp server
    // (router mode) or the single loaded model as a one-entry combo.
    m_modelCombo = new ModelComboBox(m_statusBar);
    m_modelCombo->setToolTip(Tr::tr("LLM model"));
    statusLayout->addWidget(m_modelCombo);

    // Load feedback next to the combo while the selected model loads:
    // "Loading model..." or "Downloading... NN%" for router-side fetches.
    m_modelProgressLabel = new QLabel(m_statusBar);
    m_modelProgressLabel->setVisible(false);
    statusLayout->addWidget(m_modelProgressLabel);

    m_progressRefreshTimer = new QTimer(this);
    m_progressRefreshTimer->setInterval(1000);
    connect(m_progressRefreshTimer, &QTimer::timeout,
            this, &ChatEditor::updateModelProgressLabel);

    statusLayout->addStretch();

    m_speedLabel = new QLabel(m_statusBar);
    m_speedLabel->setVisible(false);
    // Rich text: the speed state embeds a lucide glyph (see
    // lucideGlyphLabelText); the plain "Processing:" state renders
    // unchanged under this format.
    m_speedLabel->setTextFormat(Qt::RichText);
    statusLayout->addWidget(m_speedLabel);

    m_timeLabel = new QLabel(m_statusBar);
    m_timeLabel->setTextFormat(Qt::RichText);
    statusLayout->addWidget(m_timeLabel);

    m_contextLabel = new QLabel(m_statusBar);
    m_contextLabel->setVisible(false);
    // Rich text: embeds a lucide glyph (see lucideGlyphLabelText).
    m_contextLabel->setTextFormat(Qt::RichText);
    statusLayout->addWidget(m_contextLabel);

    updateTimeLabel();

    // Mid-run steering: user messages sent while a reply is being
    // generated are queued; the popup lists them and each entry can be
    // removed before it is handed to the model.
    m_steeringButton = new QToolButton(m_statusBar);
    m_steeringButton->setPopupMode(QToolButton::InstantPopup);
    m_steeringButton->setToolTip(Tr::tr("Queued messages - sent after the current step"));
    m_steeringButton->setVisible(false);
    m_steeringMenu = new QMenu(m_steeringButton);
    m_steeringButton->setMenu(m_steeringMenu);
    statusLayout->addWidget(m_steeringButton);

    // "Follow up" toggle: when checked, follow-up question suggestions are
    // generated after each complete assistant reply.
    m_followUpButton = new QToolButton(m_statusBar);
    m_followUpButton->setCheckable(true);
    m_followUpButton->setText(Tr::tr("Follow up"));
    m_followUpButton->setToolTip(Tr::tr("Generate follow-up questions after each reply"));
    m_followUpButton->setChecked(settings().followUpEnabled.value());
    connect(m_followUpButton, &QToolButton::toggled, this, [this](bool checked) {
        settings().followUpEnabled.setValue(checked);
        settings().writeSettings();
    });
    // Keep the button state in sync when the setting changes elsewhere.
    settings().followUpEnabled.addOnChanged(this, [this] {
        QSignalBlocker blocker(m_followUpButton);
        m_followUpButton->setChecked(settings().followUpEnabled.value());
    });
    statusLayout->addWidget(m_followUpButton);

    // "Title" toggle: when checked, a short conversation title is generated
    // by the model after the first assistant reply.
    m_titleButton = new QToolButton(m_statusBar);
    m_titleButton->setCheckable(true);
    m_titleButton->setText(Tr::tr("Title"));
    m_titleButton->setToolTip(Tr::tr("Generate a conversation title after the first reply"));
    m_titleButton->setChecked(settings().autoTitle.value());
    connect(m_titleButton, &QToolButton::toggled, this, [this](bool checked) {
        settings().autoTitle.setValue(checked);
        settings().writeSettings();
    });
    // Keep the button state in sync when the setting changes elsewhere.
    settings().autoTitle.addOnChanged(this, [this] {
        QSignalBlocker blocker(m_titleButton);
        m_titleButton->setChecked(settings().autoTitle.value());
    });
    statusLayout->addWidget(m_titleButton);

    // Thinking-level dropdown; entries come from the server's reported levels
    // (updateThinkingMenu()), shown only when the model supports thinking.
    m_thinkingButton = new QToolButton(m_statusBar);
    m_thinkingButton->setPopupMode(QToolButton::InstantPopup);
    // A styled QToolButton defaults to icon-only; force the label next to
    // the light-bulb icon (see lucideGlyphIcon).
    m_thinkingButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_thinkingButton->setToolTip(Tr::tr("Thinking level"));
    m_thinkingButton->setVisible(false);
    // The "L" glyph is the light-bulb icon (a styled QToolButton does not
    // evaluate rich text); re-rendered on palette/font changes (eventFilter()).
    m_thinkingButton->setIcon(lucideGlyphIcon(QLatin1Char('L'), m_thinkingButton));
    m_thinkingMenu = new QMenu(m_thinkingButton);
    m_thinkingActions = new QActionGroup(m_thinkingButton);
    m_thinkingActions->setExclusive(true);
    m_thinkingButton->setMenu(m_thinkingMenu);
    // The button's palette (theme) changes re-tint the light-bulb icon.
    m_thinkingButton->installEventFilter(this);
    updateThinkingMenu();
    // Keep the menu check and the button label in sync when the level
    // changes elsewhere (another chat editor, the settings, ...).
    settings().thinkingLevel.addOnChanged(this, [this] { syncThinkingLevel(); });
    statusLayout->addWidget(m_thinkingButton);

    updateModelCombo();

    // The Find plugin locates the support through the focused widget, so it is
    // aggregated with the top-level editor widget (works for any focus in it).
    m_findSupport = new ChatEditorFindSupport(this);
    Utils::Aggregation::aggregate({widget, m_findSupport});
    m_findPlaceHolder = new Core::FindToolBarPlaceHolder(widget);
    layout->insertWidget(1, m_findPlaceHolder);

    ChatManager &chatManager = ChatManager::instance();
    connect(m_modelCombo, qOverload<int>(&QComboBox::activated), this, [this](int idx) {
        ChatManager::instance().selectModel(m_modelCombo->itemData(idx).toString());
        applyHumanEditorMode();
    });
    connect(&chatManager, &ChatManager::modelsUpdated, this, &ChatEditor::onModelsUpdated);
    connect(&chatManager,
            &ChatManager::modelDownloadProgress,
            this,
            &ChatEditor::onModelDownloadProgress);
    connect(&chatManager,
            &ChatManager::modelLoadProgress,
            this,
            &ChatEditor::onModelLoadProgress);
    connect(&chatManager,
            &ChatManager::humanEditorReplyReady,
            this,
            &ChatEditor::onHumanEditorReplyReady);
    connect(&chatManager,
            &ChatManager::humanEditorAborted,
            this,
            &ChatEditor::onHumanEditorAborted);
    connect(&Storage::instance(),
            &Storage::messageContentUpdated,
            this,
            &ChatEditor::onMessageContentUpdated);
    connect(&chatManager, &ChatManager::messageAppended, this, &ChatEditor::onMessageAppended);
    connect(&chatManager,
            &ChatManager::pendingMessageChanged,
            this,
            &ChatEditor::onPendingMessageChanged);
    connect(&chatManager, &ChatManager::serverPropsUpdated, this, &ChatEditor::onServerPropsUpdated);
    connect(&ChatManager::instance(),
            &ChatManager::conversationRenamed,
            this,
            [this](const QString &convId) {
                if (convId != m_viewingConvId)
                    return;

                ViewingChat chat = ChatManager::instance().getViewingChat(convId);
                m_document->setPreferredDisplayName(chat.conv.name);
                EditorManager::instance()->updateWindowTitles();
            });
    connect(&ChatManager::instance(),
            &ChatManager::conversationDeleted,
            this,
            [this](const QString &convId) {
                if (convId != m_viewingConvId)
                    return;

                QString name;
                IEditor *ed = EditorManager::openEditorWithContents(
                    Constants::LLAMACPP_VIEWER_ID,
                    &name,
                    convId.toUtf8(),
                    convId,
                    EditorManager::DoNotMakeVisible | EditorManager::DoNotSwitchToEditMode
                        | EditorManager::DoNotChangeCurrentEditor);

                EditorManager::closeEditors({ed}, false);
            });
    connect(&ChatManager::instance(),
            &ChatManager::followUpQuestionsReceived,
            this,
            &ChatEditor::createFollowUpWidget);
    connect(&chatManager,
            &ChatManager::messageExtraUpdated,
            this,
            &ChatEditor::onMessageExtraUpdated);
    connect(&ChatManager::instance(),
            &ChatManager::messageDeleted,
            this,
            [this](const QString &convId) {
                if (convId == m_viewingConvId) {
                    // Refresh the entire view to update the tree
                    ViewingChat chat = ChatManager::instance().getViewingChat(m_viewingConvId);
                    refreshMessages(chat.messages, chat.conv.currNode);
                }
            });

    connect(&ChatManager::instance(),
            &ChatManager::steeringQueueChanged,
            this,
            [this](const QString &convId, int) {
                if (convId == m_viewingConvId)
                    updateSteeringButton();
            });

    connect(m_input, &ChatInput::sendRequested, this, &ChatEditor::onSendRequested);
    connect(m_input, &ChatInput::stopRequested, this, [this] { onStopRequested(false); });
    connect(m_input, &ChatInput::stopKeyPressed, this, [this] { onStopRequested(true); });
    connect(m_input, &ChatInput::editingCancelled, this, &ChatEditor::onEditingCancelled);

    // Connect to the document to get the conversation id
    connect(EditorManager::instance(),
            &EditorManager::currentEditorChanged,
            this,
            [this](Core::IEditor *editor) {
                if (editor != this)
                    return;

                const QString previousConvId = m_viewingConvId;
                const int previousScrollValue = m_scrollArea->verticalScrollBar()->value();

                m_viewingConvId = QString::fromUtf8(m_document->contents());
                ViewingChat chat = ChatManager::instance().getViewingChat(m_viewingConvId);

                // A new conversation has one root message
                if (chat.messages.size() > 1) {
                    if (m_viewingConvId == previousConvId) {
                        // Back to the same conversation (e.g. after
                        // "Go to source" opened the edited file): keep the
                        // reading position instead of pinning to the bottom.
                        refreshMessages(chat.messages, chat.conv.currNode,
                                        /* pinToBottom */ false);
                        m_scrollArea->verticalScrollBar()->setValue(previousScrollValue);
                    } else {
                        refreshMessages(chat.messages, chat.conv.currNode);
                    }
                } else {
                    ChatManager::instance().refreshServerProps();
                }

                ChatManager::instance().setCurrentConversation(m_viewingConvId);
                m_document->setPreferredDisplayName(chat.conv.name);
                // Throw-away path so the Open Editors view resolves the llama icon.
                m_document->setFilePath(chatDocumentFilePath(chat.conv.name));

                EditorManager::instance()->updateWindowTitles();

                m_input->setFocus();
            });

    // Make sure we have the markdown content before saving
    connect(EditorManager::instance(),
            &EditorManager::aboutToSave,
            this,
            [this](const Core::IDocument *document) {
                if (document == static_cast<Core::IDocument *>(m_document.get())) {
                    // Tool calls are exported as <details> blocks
                    QByteArray content;

                    for (ChatMessage *chat : std::as_const(m_messageWidgets))
                        content.append(ChatManager::messageToMarkdown(chat->message()).toUtf8());

                    m_document->setContents(content);
                }
            });

    connect(EditorManager::instance(),
            &EditorManager::editorAboutToClose,
            this,
            [this](Core::IEditor *editor) {
                // Only this chat's own close matters: closing any other editor
                // must not stop the conversation shown here.
                if (editor != this)
                    return;

                // A running task (sub-agent) keeps working in the background
                // when its editor closes; skip the title/follow-up/Human Editor cancels.
                if (ChatManager::instance().isTaskConversationRunning(m_viewingConvId))
                    return;

                ChatManager::instance().stopGenerating(m_viewingConvId);
                ChatManager::instance().cancelTitleSummary(m_viewingConvId);
                ChatManager::instance().cancelFollowUp(m_viewingConvId);

                // A pending "Human Editor" reply is discarded by closing its
                // editor; defer the close to avoid re-entering closeEditors().
                if (IEditor *humanEditor
                    = ChatManager::instance().humanEditorEditor(m_viewingConvId,
                                                                /*pendingOnly=*/true)) {
                    QPointer<IEditor> guard(humanEditor);
                    QMetaObject::invokeMethod(
                        EditorManager::instance(),
                        [guard] {
                            if (guard
                                && DocumentModel::editorsForOpenedDocuments().contains(
                                    guard.data())) {
                                EditorManager::closeEditors({guard.data()},
                                                            /*askAboutModifiedEditors=*/false);
                            }
                        },
                        Qt::QueuedConnection);
                }
            });

    // In-chat search uses the standard Find bar (Ctrl+F, F3); the editor
    // registers an IFindSupport, so no chat-specific find actions are needed.

    // Global "Send to Llama Chat" action: commits the current "Human Editor"
    // document like saving. Context is ChatManager, so it survives this editor.
    static bool sendActionRegistered = false;
    if (!sendActionRegistered) {
        sendActionRegistered = true;
        ActionBuilder sendAction(&ChatManager::instance(), Constants::LLAMACPP_SEND_ACTION);
        sendAction.setText(Tr::tr("Send to Llama Chat"));
        sendAction.setDefaultKeySequence(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Enter));
        sendAction.addOnTriggered(&ChatManager::instance(), [] {
            Core::IDocument *document = EditorManager::currentDocument();
            if (document && ChatManager::instance().isHumanEditorDocument(document))
                EditorManager::saveDocument(document);
        });
    }
}

ChatEditor::~ChatEditor()
{
    s_instances.remove(this);
    // Remove the event filters first: ~QWidget deletes children before sending
    // the final QEvent::Destroy, which would run eventFilter() on a dead widget.
    if (QWidget *w = widget()) {
        w->removeEventFilter(this);
        m_scrollArea->viewport()->removeEventFilter(this);
        m_messageContainer->removeEventFilter(this);
        if (m_connectionLabel)
            m_connectionLabel->removeEventFilter(this);
    }
    m_thinkingButton->removeEventFilter(this);
    // The aggregate would delete the find support only after the widget tree
    // (and the scrollbar overlay in it) is gone; delete it while it is alive.
    if (m_findSupport) {
        if (Utils::Aggregation::Aggregate *agg =
                Utils::Aggregation::Aggregate::parentAggregate(m_findSupport))
            agg->remove(m_findSupport);
        delete m_findSupport;
    }
    delete widget();
    // The tool bar detaches (never deletes) the status bar when the editor
    // leaves a view; the QPointer guard covers deletion with its parent.
    delete m_statusBar.data();
}

Core::IDocument *ChatEditor::document() const
{
    return m_document.data();
}

QWidget *ChatEditor::toolBar()
{
    return m_statusBar;
}

bool ChatEditor::isDesignModePreferred() const
{
    return true;
}

QWidget *ChatEditor::displayServerProps()
{
    // The welcome screen: a centred rich-text label with the model name and
    // working directory as links (details dialog / folder picker).
    m_connectionLabel = new QLabel(widget());
    m_connectionLabel->setObjectName("ServerPropsStatus");
    m_connectionLabel->setTextFormat(Qt::RichText);
    m_connectionLabel->setTextInteractionFlags(Qt::TextBrowserInteraction);
    m_connectionLabel->setOpenExternalLinks(false);
    m_connectionLabel->setWordWrap(true);
    // The filter handles right-clicks on the working-directory link (QLabel
    // has no link hit-test, so linkHovered() tracks the hovered link).
    m_connectionLabel->installEventFilter(this);
    connect(m_connectionLabel,
            &QLabel::linkHovered,
            this,
            [this](const QString &link) {
                m_workdirLinkHovered = (link == QLatin1String("dir"));
            });
    connect(m_connectionLabel,
            &QLabel::linkActivated,
            this,
            [this](const QString &link) {
                if (link == QLatin1String("model"))
                    showModelDetails();
                else if (link == QLatin1String("dir"))
                    changeWorkingDirectory();
                else if (link == QLatin1String("download")) {
                    // Refresh the welcome screen once the download finishes so
                    // the warning disappears when the definitions are in.
                    QPointer<ChatEditor> guard = this;
                    downloadSyntaxDefinitions([guard](const QString &) {
                        if (guard)
                            guard->updateConnectionLabel();
                    });
                }
            });

    updateConnectionLabel();

    return m_connectionLabel;
}

QString ChatEditor::selectedModelDisplayName() const
{
    const ChatManager &cm = ChatManager::instance();
    if (cm.isHumanEditor())
        return Tr::tr("Human Editor");
    const QString selected = cm.selectedModel();
    if (!selected.isEmpty())
        return selected;
    // Single-model server that does not expose /models: fall back to the
    // loaded model's file name from the server props.
    const QString name = FilePath::fromUserInput(cm.serverProps().model_path).fileName();
    return name.isEmpty() ? QStringLiteral("model") : name;
}

void ChatEditor::updateConnectionLabel()
{
    if (!m_connectionLabel)
        return;
    const QString model = selectedModelDisplayName();
    const QString dir = toolsWorkingDirectory().toUserOutput();
    // The model and directory are links; the markup is not translatable, so
    // it is substituted through placeholders into the translatable sentence.
    const QString modelLink =
        QStringLiteral("<a href=\"model\" style=\"color:Token_Accent_Default\">%1</a>")
            .arg(escapeHtml(model));
    const QString dirLink =
        QStringLiteral("<a href=\"dir\" style=\"color:Token_Accent_Default\">%1</a>")
            .arg(escapeHtml(dir));
    const QString connectionLine =
        Tr::tr("You are connected to %1 using %2 as current directory").arg(modelLink, dirLink);
    // Warning shown when the full KSyntaxHighlighting definition set is not
    // downloaded yet; link markup is substituted through placeholders.
    QString warningFragment;
    const QStringList missing = missingCommonSyntaxDefinitions();
    if (missing.size() >= 2) {
        const QString downloadLink =
            QStringLiteral("<a href=\"download\" style=\"color:Token_Accent_Default\">%1</a>")
                .arg(escapeHtml(Tr::tr("Download definitions")));
        const QString problem =
            Tr::tr("%1 and %2 (and other syntax definitions) are missing, so "
                   "matching code snippets will not be highlighted. %3")
                .arg(escapeHtml(missing.first()), escapeHtml(missing.at(1)), downloadLink);
        warningFragment =
            QStringLiteral("<div style=\"margin-top:5px; "
                           "color:Token_Notification_Alert_Default\">")
            + problem + QStringLiteral("</div>");
    }
    // Each visible text is its own translatable string (no markup). The table
    // width is an HTML width attribute (~85%), not CSS: Qt wraps the rows at it.
    const int tableWidth = int(m_scrollArea->viewport()->width() * 0.85);
    const QString tableTag = tableWidth > 0
        ? QStringLiteral("<table width=\"%1\">").arg(tableWidth)
        : QStringLiteral("<table>");
    m_connectionLabel->setText(replaceThemeColorNamesWithRGBNames(
        Tr::tr("<html><body style=\"color:Token_Text_Muted; font-size:14px\">"
               "<div align='center'>"
               "<div style=\"font-size:20px; font-weight:bold; "
               "color:Token_Text_Default\">%1</div>"
               "%5<tr><td>"
               "<hr/>"
               "<div style=\"margin-top: 5px\">%2</div>"
               "<div style=\"margin-top: 5px\">%3</div>"
               "%4"
               "</td></tr></table>"
               "</div>"
               "</body></html>")
            .arg(Tr::tr("Hello there"),
                 connectionLine,
                 Tr::tr("Type a message or upload files to get started"),
                 warningFragment,
                 tableTag)));
    m_connectionLabel->setToolTip(Tr::tr(
        "Click the model name to see its details, or the directory to change "
        "where the tools run (right-click it to reset the directory to the "
        "project)."));
}

void ChatEditor::removePropsWidget()
{
    if (m_propsWidget) {
        m_propsWidget->deleteLater();
        m_propsWidget = nullptr;
        // The connection label is a child of the welcome widget; drop the
        // reference now so a (deferred) deleteLater() cannot leave it
        // dangling while a project/model change tries to refresh it.
        m_connectionLabel = nullptr;
        m_workdirLinkHovered = false;
        // The welcome screen centred the message area; messages are top
        // aligned, so restore the layout's default alignment.
        m_messageLayout->setAlignment(Qt::AlignTop);
    }
}

void ChatEditor::showWelcomeScreen()
{
    removePropsWidget();
    if (m_propsWidget)
        return;
    m_propsWidget = displayServerProps();
    // The welcome screen is the only item in the message area, so centre it
    // (the messages themselves are top aligned, see removePropsWidget()).
    m_messageLayout->setAlignment(Qt::AlignCenter);
    m_messageLayout->insertWidget(0, m_propsWidget);
}

void ChatEditor::showModelDetails()
{
    const auto &sp = ChatManager::instance().serverProps();

    QDialog dialog(widget());
    dialog.setWindowTitle(Tr::tr("Model Details"));
    dialog.resize(800, 600);

    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);

    auto addRow = [&](const QString &label, const QString &value) {
        auto *valueLabel = new QLabel(value.isEmpty() ? QStringLiteral("-") : value, &dialog);
        valueLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
        valueLabel->setWordWrap(true);
        form->addRow(label, valueLabel);
    };

    addRow(Tr::tr("Model:"), selectedModelDisplayName());
    addRow(Tr::tr("Model path:"), FilePath::fromUserInput(sp.model_path).toUserOutput());
    if (!sp.model_ftype.isEmpty())
        addRow(Tr::tr("Type:"), sp.model_ftype);
    if (sp.total_slots > 0)
        addRow(Tr::tr("Parallel slots:"), QString::number(sp.total_slots));
    addRow(Tr::tr("Context:"), sp.n_ctx > 0 ? QString("%L1").arg(sp.n_ctx) : QString());
    addRow(Tr::tr("Vision:"), sp.modalities.vision ? Tr::tr("yes") : Tr::tr("no"));
    addRow(Tr::tr("Audio:"), sp.modalities.audio ? Tr::tr("yes") : Tr::tr("no"));
    if (!sp.bos_token.isEmpty())
        addRow(Tr::tr("BOS token:"), sp.bos_token);
    if (!sp.eos_token.isEmpty())
        addRow(Tr::tr("EOS token:"), sp.eos_token);
    if (!sp.reasoningEffortLevels.isEmpty())
        addRow(Tr::tr("Reasoning effort:"), sp.reasoningEffortLevels.join(QStringLiteral(", ")));
    if (!sp.build_info.isEmpty())
        addRow(Tr::tr("Build:"), sp.build_info);

    // Read-only Jinja view of the server's chat template; the highlighter is
    // parented to the document, so it lives as long as the dialog.
    auto addTemplate = [&](const QString &label, const QString &templateText) {
        if (templateText.isEmpty())
            return;
        auto *view = new QPlainTextEdit(&dialog);
        view->setReadOnly(true);
        view->setLineWrapMode(QPlainTextEdit::NoWrap);
        view->setPlainText(templateText);
        view->setFont(TextEditor::globalFontSettings().data().font());
        new JinjaHighlighter(view->document());
        form->addRow(label, view);
    };
    if (sp.chat_template.isEmpty() && sp.chat_template_tool_use.isEmpty())
        addRow(Tr::tr("Chat template:"),
               Tr::tr("Not reported by the server (the model is not loaded?)."));
    addTemplate(Tr::tr("Chat template:"), sp.chat_template);
    addTemplate(Tr::tr("Tool-use template:"), sp.chat_template_tool_use);

    layout->addLayout(form);

    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    auto *closeButton = new QPushButton(Tr::tr("Close"), &dialog);
    connect(closeButton, &QPushButton::clicked, &dialog, &QDialog::accept);
    buttons->addWidget(closeButton);
    layout->addLayout(buttons);

    dialog.exec();
}

void ChatEditor::changeWorkingDirectory()
{
    const QString startDir = toolsWorkingDirectory().toUserOutput();
    const QString dir = QFileDialog::getExistingDirectory(widget(),
                                                          Tr::tr("Select Working Directory"),
                                                          startDir,
                                                          QFileDialog::ShowDirsOnly);
    if (dir.isEmpty())
        return;

    setToolsWorkingDirectory(dir);
    updateConnectionLabel();
}

void ChatEditor::showWorkingDirectoryResetMenu(const QPoint &globalPos)
{
    if (execWorkingDirectoryResetMenu(m_connectionLabel, globalPos))
        updateConnectionLabel();
}

void ChatEditor::createFollowUpWidget(const QString &convId,
                                      qint64 leafNodeId,
                                      const QStringList &questions)
{
    if (convId != m_viewingConvId)
        return;

    if (m_followUpWidget) {
        m_followUpWidget->deleteLater();
        m_followUpWidget = nullptr;
    }

    if (questions.isEmpty())
        return; // nothing to show

    m_followUpWidget = new QWidget(widget());
    QVBoxLayout *lay = new QVBoxLayout(m_followUpWidget);
    lay->setContentsMargins(0, 0, 0, 0);

    QLabel *title = new QLabel(Tr::tr("Follow-up questions:"), m_followUpWidget);
    title->setObjectName("FollowUpLabel");
    lay->addWidget(title);

    for (const QString &q : questions) {
        QPushButton *btn = new QPushButton(q, m_followUpWidget);
        btn->setFlat(true);
        btn->setObjectName("FollowUpQuestion");

        // capture convId / leafNodeId / question in the lambda
        connect(btn, &QPushButton::clicked, this, [this, convId, leafNodeId, q]() {
            // The view jumps to the bottom when the user message is appended.
            ChatManager::instance().sendMessage(convId, leafNodeId, q, {}, [](qint64) {});
        });

        lay->addWidget(btn);
    }

    m_followUpWidget->setStyleSheet(replaceThemeColorNamesWithRGBNames(R"(
            QLabel#FollowUpLabel {
                color: Token_Text_Muted;
            }
            QPushButton#FollowUpQuestion {
                background: transparent;
                border: none;
                color: Token_Text_Muted;
                text-align: left;
                margin-left: 20px;
            }
            QPushButton#FollowUpQuestion:hover {
                color: Token_Text_Default;
                text-decoration:underline;
            }
        )"));

    lay->addStretch();
    // Append below the regular messages. No explicit scroll: the
    // AutoScrollArea follows on its own while the user is pinned to the
    // bottom.
    m_messageLayout->addWidget(m_followUpWidget);
}

void ChatEditor::refreshMessages(const QVector<Message> &messages,
                                 qint64 leafNodeId,
                                 bool pinToBottom)
{
    // The message widgets are about to be deleted, and the find support's
    // matches (and scrollbar markers) point into them.
    if (m_findSupport)
        m_findSupport->dropMatches();

    // Clean old widgets
    qDeleteAll(m_messageWidgets);
    m_messageWidgets.clear();

    // Delete old welcome screen if it exists
    removePropsWidget();

    if (m_followUpWidget) {
        m_followUpWidget->deleteLater();
        m_followUpWidget = nullptr;
    }

    // Filter the messages that belong to the requested leaf node
    const QVector<Message> currNodes
        = ChatManager::displayMessagesForLeaf(messages, leafNodeId, true);

    QMap<qint64, Message> map;
    for (const Message &m : messages) {
        map.insert(m.id, m);
    }

    for (const Message &msg : currNodes) {
        if (msg.parent < 0 || msg.type == "root")
            continue; // skip leaf nodes

        int siblingIdx = 0;
        QVector<qint64> siblings;
        const Message *parent = &map[msg.parent];
        for (qint64 cid : parent->children) {
            siblings.append(cid);
            if (msg.id == cid)
                siblingIdx = siblings.size();
        }

        // find the leaf of each child
        QVector<qint64> leafs;
        for (qint64 cid : siblings) {
            // simple traversal to leaf
            const Message *cur = &map[cid];
            while (!cur->children.isEmpty())
                cur = &map[cur->children.back()];
            leafs.append(cur->id);
        }

        ChatMessage *w = new ChatMessage(msg, leafs, siblingIdx, widget());
        connect(w, &ChatMessage::editRequested, this, &ChatEditor::onEditRequested);
        connect(w, &ChatMessage::regenerateRequested, this, &ChatEditor::onRegenerateRequested);
        connect(w, &ChatMessage::siblingChanged, this, &ChatEditor::onSiblingChanged);
        connect(w, &ChatMessage::deleteRequested, this, &ChatEditor::onDeleteMessageRequested);
        m_messageLayout->addWidget(w);
        m_messageWidgets.append(w);
    }

    // Update the status bar labels for the last assistant message
    if (m_messageWidgets.size() > 0 && !m_messageWidgets.last()->isUser()
        && !m_messageWidgets.last()->isTool()) {
        const Message &lastMsg = m_messageWidgets.last()->message();
        updateSpeedLabel(lastMsg);
        updateContextLabel(lastMsg);
    }
    updateTimeLabel();
    updateSteeringButton();

    // If there were no messages, show the welcome screen (centred in the
    // message area, like Qt Creator's "Welcome" page).
    if (m_messageWidgets.isEmpty() && !m_propsWidget)
        showWelcomeScreen();

    // Only pin the view to the bottom when asked; a font-zoom rebuild
    // (pinToBottom == false) must keep the user where they were reading.
    if (pinToBottom)
        scrollToBottom();

    // Let the layout system size the widgets before reading the heights; only
    // layout events are dispatched, so this cannot re-enter refreshMessages().
    QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::Resize);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::Paint);
    fixMessageHeights();

    // The message widgets were rebuilt, which dropped any active find
    // highlights; bring them back, now that the labels have their final size.
    if (m_findSupport)
        m_findSupport->reapplyHighlights();
}

// Explicitly set each message row's height to bypass Qt's heightForWidth
// caching (see MarkdownLabel::notifyGeometryChanged() for details).
void ChatEditor::fixMessageHeights()
{
    for (ChatMessage *msg : std::as_const(m_messageWidgets)) {
        MarkdownLabel *label = msg->markdownLabel();
        if (!label)
            continue;

        // Fixed height on the message only: a fixed label height causes an
        // infinite layout loop (the document reflows asynchronously).
        msg->recomputeFixedHeight();
    }

    m_messageContainer->updateGeometry();
    m_messageLayout->activate();
}

// ---------------------------------------------------------------------------
// Font zoom
// ---------------------------------------------------------------------------

void ChatEditor::zoomFont(int direction, QWidget *indicatorWidget)
{
    // 10% per step, clamped to the aspect's range.  The value is persisted
    // immediately; the (expensive) re-render is debounced per editor so a
    // burst of Ctrl+mouse-wheel notches only re-renders once the user pauses.
    const int newZoom = qBound(50, settings().chatFontZoom.value() + direction * 10, 300);
    // Show the resulting size right away - also at the clamped ends, as
    // feedback - even though the re-render is still debounced.
    showZoomIndicator(indicatorWidget, newZoom);
    if (newZoom == settings().chatFontZoom.value())
        return;
    settings().chatFontZoom.setValue(newZoom);
    settings().apply();
    settings().writeSettings();
    for (ChatEditor *editor : std::as_const(s_instances))
        if (editor->widget() && editor->widget()->isVisible())
            editor->m_zoomDebounceTimer->start();
}

void ChatEditor::resetFontZoom(QWidget *indicatorWidget)
{
    showZoomIndicator(indicatorWidget, 100);
    if (settings().chatFontZoom.value() == 100)
        return;
    settings().chatFontZoom.setValue(100);
    settings().apply();
    settings().writeSettings();
    for (ChatEditor *editor : std::as_const(s_instances))
        if (editor->widget() && editor->widget()->isVisible())
            editor->m_zoomDebounceTimer->start();
}

void ChatEditor::showZoomIndicator(QWidget *widget, int zoom)
{
    // The indicator is centered on its parent; with a null \a widget (the
    // keyboard commands), the focused chat editor is the one being zoomed.
    if (!widget) {
        const QWidget *focusWidget = QApplication::focusWidget();
        for (ChatEditor *editor : std::as_const(s_instances)) {
            QWidget *w = editor->widget();
            if (w && (w == focusWidget || w->isAncestorOf(focusWidget))) {
                widget = w;
                break;
            }
        }
    }
    if (!widget)
        return;
    Utils::FadingIndicator::showText(widget, Tr::tr("Zoom: %1%").arg(zoom),
                                     Utils::FadingIndicator::SmallText);
}

void ChatEditor::applyFontZoom()
{
    if (m_viewingConvId.isEmpty())
        return;
    // Re-render every message at the new font size.  Rebuild the view the
    // same way refreshMessages() does, but keep the current scroll position
    // instead of jumping to the bottom (zooming should not yank the view).
    const int scrollValue = m_scrollArea->verticalScrollBar()->value();
    ViewingChat chat = ChatManager::instance().getViewingChat(m_viewingConvId);
    refreshMessages(chat.messages, chat.conv.currNode, /* pinToBottom */ false);
    m_scrollArea->verticalScrollBar()->setValue(scrollValue);
}

void ChatEditor::onMessageAppended(const Message &msg, qint64 pendingId)
{
    if (msg.convId != m_viewingConvId)
        return;

    ViewingChat chat = ChatManager::instance().getViewingChat(msg.convId);

    // A user/tool message that does not extend the currently shown leaf
    // switches the visible branch (e.g. the user edited an old message) -
    // fall back to a filtered rebuild for that case.
    if (pendingId < 0 && !m_messageWidgets.isEmpty()
        && m_messageWidgets.last()->message().id != msg.parent) {
        refreshMessages(chat.messages, msg.id);

        m_input->setIsGenerating(ChatManager::instance().isGenerating(msg.convId));
        scrollToBottom();
        return;
    }

    // Delete old welcome screen if it exists
    removePropsWidget();

    if (m_followUpWidget) {
        m_followUpWidget->deleteLater();
        m_followUpWidget = nullptr;
    }

    QMap<qint64, Message> map;
    for (const Message &m : chat.messages)
        map.insert(m.id, m);

    // Skip root / orphan messages
    if (msg.type == "root")
        return;

    int siblingIdx = 1;
    QVector<qint64> siblings;
    if (msg.parent >= 0) {
        const Message *parent = &map[msg.parent];
        for (qint64 cid : parent->children) {
            siblings.append(cid);
            if (msg.id == cid)
                siblingIdx = siblings.size(); // 1-based index
        }
    }

    // Find the leaf of each sibling
    QVector<qint64> leafs;
    for (qint64 cid : siblings) {
        const Message *cur = &map[cid];
        while (!cur->children.isEmpty())
            cur = &map[cur->children.back()];
        leafs.append(cur->id);
    }

    ChatMessage *w{nullptr};
    auto it = std::find_if(m_messageWidgets.begin(),
                           m_messageWidgets.end(),
                           [this, msg, pendingId](ChatMessage *cm) {
                               return cm->message().id == (pendingId < 0 ? msg.id : pendingId);
                           });
    if (it == m_messageWidgets.end()) {
        w = new ChatMessage(msg, leafs, siblingIdx, widget());
        connect(w, &ChatMessage::editRequested, this, &ChatEditor::onEditRequested);
        connect(w, &ChatMessage::regenerateRequested, this, &ChatEditor::onRegenerateRequested);
        connect(w, &ChatMessage::siblingChanged, this, &ChatEditor::onSiblingChanged);
        connect(w, &ChatMessage::deleteRequested, this, &ChatEditor::onDeleteMessageRequested);

        preWrapDocument(w);

        m_messageLayout->addWidget(w);
        m_messageWidgets.append(w);
    } else {
        w = *it;
        w->message() = msg;

        w->setSiblingIdx(siblingIdx);
        w->setSiblingLeafIds(leafs);

        w->renderMarkdown(msg.content, true);
        w->messageCompleted(true);
    }

    // Only assistant messages carry timing data; for user/tool messages the
    // last assistant's values are kept.
    if (msg.role == "assistant") {
        updateSpeedLabel(msg);
        updateContextLabel(msg);
        updateTimeLabel();
    }

    // Stay in the "generating" state while a tool is still executing
    // asynchronously (e.g. a web search in flight).
    m_input->setIsGenerating(ChatManager::instance().isGenerating(msg.convId));

    // Only force the view to the bottom when the user sent a message; for
    // assistant/tool appends the AutoScrollArea keeps following on its own
    // while the user is pinned to the bottom.
    if (msg.role == "user")
        scrollToBottom();

    // Settle layout and heights synchronously (like refreshMessages()): the
    // new bubble is measured at its real width, not the 300 px default.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::Resize);
    fixMessageHeights();
}

// Pre-wrap the new document at its final width: an unshown QTextDocument
// wraps at 300 px, so the first size hint would be wrong (a visible jump).
void ChatEditor::preWrapDocument(ChatMessage *w)
{
    int refWidth = 0;
    if (!m_messageWidgets.isEmpty())
        refWidth = m_messageWidgets.last()->width();
    if (refWidth <= 0)
        refWidth = m_messageContainer->width();
    if (refWidth > 0)
        // 20 px = the ChatMessage's left+right contents margins.
        w->markdownLabel()->document()->setTextWidth(qMax(refWidth - 20, 100));
}

void ChatEditor::onPendingMessageChanged(const Message &pm)
{
    if (pm.convId != m_viewingConvId)
        return;

    QString content = pm.content;
    if (!pm.toolCallInProgress.isEmpty()) {
        // Show the concrete operation ("Add src/main.cpp") once the partial
        // arguments reveal it, otherwise fall back to the bare tool name.
        const QString label = pm.toolCallPreview.isEmpty()
                                  ? QStringLiteral("Preparing %1 ...")
                                        .arg(pm.toolCallInProgress.toHtmlEscaped())
                                  : QStringLiteral("%1 ...").arg(pm.toolCallPreview.toHtmlEscaped());
        const QString preparing =
            QStringLiteral("<img src=\"spinner://tool\" style=\"vertical-align: middle;\"/> ") + label;
        if (!content.isEmpty())
            content += QLatin1String("\n\n");
        content += preparing;
    }

    ChatMessage *w = nullptr;

    auto it = std::find_if(m_messageWidgets.begin(),
                           m_messageWidgets.end(),
                           [this, pm](ChatMessage *cm) { return cm->message().id == pm.id; });
    if (it == m_messageWidgets.end() && content.trimmed().isEmpty()
        && pm.reasoning.trimmed().isEmpty()) {
        // The first SSE events (progress, timings) arrive before any content or
        // thinking: skip the empty bubble, it would push the viewport up twice.
        m_input->setIsGenerating(true);
        updateSpeedLabel(pm);
        updateContextLabel(pm);
        updateTimeLabel();
        return;
    }
    if (it == m_messageWidgets.end()) {
        // Add a "loading" bubble
        Message msg;
        msg.id = pm.id;
        msg.role = "assistant";
        msg.content = content;
        msg.reasoning = pm.reasoning;
        msg.children.clear();

        // completed=false: the bubble is still streaming; the ctor must not
        // finish() the markdown label (see the ctor comment there).
        w = new ChatMessage(msg, {}, 0, widget(), /* completed */ false);
        preWrapDocument(w);

        m_messageLayout->addWidget(w);
        m_messageWidgets.append(w);
        connect(w, &ChatMessage::editRequested, this, &ChatEditor::onEditRequested);
        connect(w, &ChatMessage::regenerateRequested, this, &ChatEditor::onRegenerateRequested);
        connect(w, &ChatMessage::siblingChanged, this, &ChatEditor::onSiblingChanged);
        connect(w, &ChatMessage::deleteRequested, this, &ChatEditor::onDeleteMessageRequested);
    } else {
        w = *it;
        w->message().reasoning = pm.reasoning;
        w->renderMarkdown(content);
        w->message().content = content;
    }
    w->messageCompleted(false);
    m_input->setIsGenerating(true);

    updateSpeedLabel(pm);
    updateContextLabel(pm);
    updateTimeLabel();

    // No explicit scroll: while the user is pinned to the bottom the
    // AutoScrollArea follows the growing content, and we must not yank the
    // view down while the user is reading further up.
}

void ChatEditor::onSendRequested(const QString &text, const QList<QVariantMap> &extra)
{
    const Conversation conv = ChatManager::instance().currentConversation();

    if (m_editedMessage) {
        // The view jumps to the bottom when the new user message is appended.
        ChatManager::instance().replaceMessageAndGenerate(m_editedMessage->convId,
                                                          m_editedMessage->parent,
                                                          text,
                                                          extra,
                                                          [](qint64) {});
        m_editedMessage.reset();
    } else {
        ChatManager::instance().sendMessage(conv.id,
                                            conv.currNode,
                                            text,
                                            extra,
                                            [](qint64) {});
    }

    scrollToBottom();
}

void ChatEditor::onStopRequested(bool fromKey)
{
    // This editor's own conversation, not the globally "current" one: the
    // stop button and Escape act on the chat shown in this editor.
    const QString convId = m_viewingConvId;

    // Stopping a running task (sub-agent) conversation fails the "task" tool
    // waiting in the parent conversation, so an Escape key (easy to press
    // by accident) asks for confirmation first; the stop button does not.
    if (fromKey && ChatManager::instance().isTaskConversationRunning(convId)
            && QMessageBox::question(widget(),
                                     Tr::tr("Stop Task"),
                                     Tr::tr("The task is still running. Do you really want "
                                            "to stop it?"))
            != QMessageBox::Yes) {
        return;
    }

    // A "Human Editor" reply in progress: closing its (unsaved) editor
    // discards the pending message.
    if (IEditor *editor = ChatManager::instance().humanEditorEditor(convId,
                                                                    /*pendingOnly=*/true)) {
        EditorManager::closeEditors({editor}, /*askAboutModifiedEditors=*/false);
        return;
    }

    ChatManager::instance().stopGenerating(convId);

    m_input->setIsGenerating(false);
}

bool ChatEditor::eventFilter(QObject *obj, QEvent *event)
{
    // The thinking button's light-bulb icon is a rendered icon-font glyph,
    // so re-render it when the button's palette (theme) or font changes.
    if (obj == m_thinkingButton
            && (event->type() == QEvent::PaletteChange
                || event->type() == QEvent::FontChange)) {
        m_thinkingButton->setIcon(lucideGlyphIcon(QLatin1Char('L'), m_thinkingButton));
    }

    // The welcome screen's table width (see updateConnectionLabel())
    // follows the message area's width.
    if (obj == m_scrollArea->viewport() && event->type() == QEvent::Resize) {
        if (m_connectionLabel)
            updateConnectionLabel();
        // The messages re-wrap at the new width, which moves the find
        // matches; refresh the scrollbar markers.
        if (m_findSupport)
            m_findSupport->viewportResized();
    }

    // Right-click on the working directory link in the welcome screen: the
    // reset shortcuts (a left click opens the folder picker).  The link under
    // the cursor is tracked from linkHovered() (see displayServerProps()).
    if (obj == m_connectionLabel
        && event->type() == QEvent::ContextMenu && m_workdirLinkHovered) {
        auto *ce = static_cast<QContextMenuEvent *>(event);
        showWorkingDirectoryResetMenu(ce->globalPos());
        return true;
    }

    // Esc stops an in-progress generation from any widget in the editor; the
    // ChatInput consumes it first when its children have focus.
    if (obj == widget() && event->type() == QEvent::ShortcutOverride) {
        if (auto *keyEvent = static_cast<QKeyEvent *>(event);
            keyEvent->key() == Qt::Key_Escape) {
            if (m_findPlaceHolder->isVisible()) {
                // One Escape hides the find bar and refocuses the input; the
                // standard bar's Escape only moves focus out. Accepting the
                // override also stops the global "Return to Editor" action.
                Core::Find::hideFindToolBar();
                m_input->textEdit()->setFocus();
                return true;
            }
            if (m_input->isGenerating()) {
                onStopRequested(true);
                return true;
            }
        }
    }

    // Ctrl+wheel zooms the font; both the viewport and the container are
    // filtered (see the constructor for why).
    if ((obj == m_scrollArea->viewport() || obj == m_messageContainer)
        && event->type() == QEvent::Wheel) {
        if (auto *wheelEvent = static_cast<QWheelEvent *>(event);
            (wheelEvent->modifiers() & Qt::ControlModifier) != 0
            && wheelEvent->angleDelta().y() != 0) {
            // The keyboard focus may be elsewhere, so show the indicator on
            // the editor the wheel actually happened on.
            zoomFont(wheelEvent->angleDelta().y() > 0 ? +1 : -1, widget());
            return true;
        }
    }

    // File drops anywhere in the conversation (on a message, the welcome
    // screen or the empty space) attach the files to the input, exactly
    // like dropping them on the input itself.
    if ((obj == m_scrollArea->viewport() || obj == m_messageContainer)
        && (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove
            || event->type() == QEvent::Drop)) {
        auto *dropEvent = static_cast<QDropEvent *>(event);
        if (event->type() == QEvent::Drop) {
            m_input->addFilesFromMimeData(dropEvent->mimeData());
            return true;
        }
        const bool droppable = dynamic_cast<const Utils::DropMimeData *>(dropEvent->mimeData())
                               || dropEvent->mimeData()->hasUrls();
        if (droppable)
            dropEvent->acceptProposedAction();
        return true;
    }

    return Core::IEditor::eventFilter(obj, event);
}

void ChatEditor::onEditRequested(const Message &sentMsg)
{
    // \a sentMsg is owned by the sending ChatMessage widget; opening the
    // "Human Editor" below can change the current editor and so refresh
    // (and delete) the message widgets.
    const Message msg = sentMsg;
    // "Human Editor" mode: the whole assistant message is edited in place in
    // a text editor split next to the chat; saving commits the change.
    if (msg.role == "assistant" && ChatManager::instance().isHumanEditor()) {
        openHumanEditorDocument(msg.convId, msg.id, msg.content);
        return;
    }

    m_editedMessage = msg;
    m_input->setEditingText(msg.content, msg.extra);
    m_speedLabel->setVisible(false);
}

void ChatEditor::onEditingCancelled()
{
    m_editedMessage.reset();
    m_input->setEditingText({}, {});
    m_speedLabel->setVisible(false);
}

void ChatEditor::onRegenerateRequested(const Message &msg)
{
    Message msgCopy = msg;
    ViewingChat chat = ChatManager::instance().getViewingChat(msg.convId);

    // refreshMessages will invalidate msg, which part of a ChatMessage object
    refreshMessages(chat.messages, msgCopy.parent);

    // The view jumps to the bottom via the refreshMessages call above.
    ChatManager::instance().replaceMessageAndGenerate(msgCopy.convId,
                                                      msgCopy.parent,
                                                      QString(),
                                                      msgCopy.extra,
                                                      [](qint64) {});
}

void ChatEditor::onSiblingChanged(qint64 siblingId)
{
    Conversation c = ChatManager::instance().currentConversation();
    ViewingChat chat = ChatManager::instance().getViewingChat(c.id);

    refreshMessages(chat.messages, siblingId);
}

void ChatEditor::updateThinkingMenu()
{
    // The entries are the levels the active model offers
    // (ChatManager::thinkingLevels()); the button is disabled when none is.
    const QStringList levels = ChatManager::instance().thinkingLevels();

    QList<QPair<QString, QString>> entries;
    for (const QString &level : levels)
        entries.append({level, thinkingLevelDisplay(level)});

    // Replace the previous actions (they are the menu's children and leave
    // the exclusive action group when destroyed).
    const QList<QAction *> oldActions = m_thinkingMenu->actions();
    for (QAction *action : oldActions) {
        m_thinkingMenu->removeAction(action);
        action->deleteLater();
    }
    for (const auto &entry : entries) {
        auto *action = m_thinkingMenu->addAction(entry.second);
        action->setCheckable(true);
        action->setData(entry.first);
        m_thinkingActions->addAction(action);
        connect(action,
                &QAction::triggered,
                this,
                [this, level = entry.first]() {
                    settings().thinkingLevel.setValue(level);
                    settings().writeSettings();
                });
    }
    m_thinkingButton->setEnabled(levels.size() > 2);
    // Also set in the constructor: the props may have arrived before this
    // editor existed, so no serverPropsUpdated() will follow.
    m_thinkingButton->setVisible(ChatManager::instance().serverSupportsThinking());
    syncThinkingLevel();
}

void ChatEditor::syncThinkingLevel()
{
    // The stored level may not be offered by the active model's menu (the
    // model changed): it resolves to "default" then, like the payload does.
    const QString level = ChatManager::instance().resolvedThinkingLevel();
    const QString label = thinkingLevelDisplay(level);
    if (m_thinkingMenu) {
        const QList<QAction *> actions = m_thinkingMenu->actions();
        for (QAction *a : std::as_const(actions))
            a->setChecked(a->data().toString() == level);
    }
    // The light-bulb icon does not depend on the level: it is set once when
    // the button is created and re-rendered only on palette/font changes
    // (see eventFilter()).
    m_thinkingButton->setText(label);
    m_thinkingButton->setToolTip(
        Tr::tr("Thinking level: %1 (applies to new messages)").arg(label));
}

void ChatEditor::onModelsUpdated()
{
    updateModelCombo();
    applyHumanEditorMode();
    updateModelProgressLabel();
    // The active model is part of the welcome screen's connection line.
    updateConnectionLabel();
}

void ChatEditor::onModelDownloadProgress(const QString &modelId, qint64 done, qint64 total)
{
    if (!m_progressClock.isValid())
        m_progressClock.start();
    m_progressModelId = modelId;
    m_lastDoneBytes = done;
    m_lastTotalBytes = total;
    m_lastDonePercent = total > 0 ? int(done * 100 / total) : -1;
    m_lastDownloadProgressMs = m_progressClock.elapsed();
    updateModelProgressLabel();
}

void ChatEditor::onModelLoadProgress(const QString &modelId, const QStringList &stages,
                                     const QString &current, double value)
{
    if (!m_progressClock.isValid())
        m_progressClock.start();
    m_progressModelId = modelId;
    m_lastLoadStages = stages;
    m_lastLoadStage = current;
    m_lastLoadValue = value;
    m_lastLoadProgressMs = m_progressClock.elapsed();
    updateModelProgressLabel();
}

void ChatEditor::updateModelProgressLabel()
{
    if (!m_modelProgressLabel)
        return;
    const QString selected = ChatManager::instance().selectedModel();
    // Samples from another model's load must not leak into this one's display.
    if (selected != m_progressModelId)
        resetModelProgressSamples();
    const QList<ChatManager::ModelEntry> models = ChatManager::instance().models();
    QString status;
    for (const auto &m : models) {
        if (m.id == selected) {
            status = m.status;
            break;
        }
    }
    if (status != QLatin1String("loading")) {
        // Not loading (loaded, unloaded, or not in the list): no feedback.
        resetModelProgressSamples();
        m_modelProgressLabel->setVisible(false);
        m_progressRefreshTimer->stop();
        return;
    }
    if (!m_progressClock.isValid())
        m_progressClock.start();
    const qint64 elapsed = m_progressClock.elapsed();
    // A stalled load (or a dead feed) must not keep the label up forever;
    // without any event yet there is nothing to hide, so skip the cap.
    const qint64 lastEvent = qMax(m_lastDownloadProgressMs, m_lastLoadProgressMs);
    const qint64 sinceEvent = lastEvent >= 0 ? elapsed - lastEvent : elapsed - m_progressShownMs;
    if ((lastEvent >= 0 || m_modelProgressLabel->isVisible()) && sinceEvent > kProgressStaleMs) {
        resetModelProgressSamples();
        m_modelProgressLabel->setVisible(false);
        m_progressRefreshTimer->stop();
        return;
    }
    // A download event within the freshness window is still the live story;
    // after that the transfer is done and the weights are mapping.
    const bool freshDownload = m_lastDownloadProgressMs >= 0
                               && elapsed - m_lastDownloadProgressMs < kProgressFreshnessMs;
    if (freshDownload && m_lastDoneBytes > 0) {
        const QString text = m_lastDonePercent >= 0
                                 ? Tr::tr("Downloading... %1%").arg(m_lastDonePercent)
                                 : Tr::tr("Downloading... %1").arg(formatByteSize(m_lastDoneBytes));
        m_modelProgressLabel->setText(text);
        m_modelProgressLabel->setToolTip(
            Tr::tr("The server is downloading the model's files: %1 of %2")
                .arg(formatByteSize(m_lastDoneBytes), formatByteSize(m_lastTotalBytes)));
    } else if (m_lastLoadProgressMs >= 0
               && elapsed - m_lastLoadProgressMs < kProgressFreshnessMs) {
        // The server sends the active stage's 0..1 only, so the overall
        // percent is (stage index + stage value) / stage count.
        double value = qBound(0.0, m_lastLoadValue, 1.0);
        const int index = m_lastLoadStages.indexOf(m_lastLoadStage);
        if (!m_lastLoadStages.isEmpty() && index >= 0)
            value = (index + value) / m_lastLoadStages.size();
        m_modelProgressLabel->setText(Tr::tr("Loading model... %1%").arg(int(value * 100)));
        m_modelProgressLabel->setToolTip(
            Tr::tr("Loading the %1...").arg(loadStageName(m_lastLoadStage)));
    } else {
        m_modelProgressLabel->setText(Tr::tr("Loading model..."));
        m_modelProgressLabel->setToolTip({});
    }
    if (!m_modelProgressLabel->isVisible())
        m_progressShownMs = elapsed;
    m_modelProgressLabel->setVisible(true);
    m_progressRefreshTimer->start();
}

void ChatEditor::resetModelProgressSamples()
{
    m_progressModelId.clear();
    m_lastDownloadProgressMs = -1;
    m_lastDoneBytes = 0;
    m_lastTotalBytes = 0;
    m_lastDonePercent = -1;
    m_lastLoadStages.clear();
    m_lastLoadStage.clear();
    m_lastLoadValue = 0.0;
    m_lastLoadProgressMs = -1;
    // The staleness cap counts from here, so a reset mid-display (e.g. a
    // model switch) cannot hide the new load's label right away.
    m_progressShownMs = m_progressClock.isValid() ? m_progressClock.elapsed() : -1;
}

void ChatEditor::applyHumanEditorMode()
{
    const bool on = ChatManager::instance().isHumanEditor();
    for (ChatMessage *w : std::as_const(m_messageWidgets))
        w->setHumanEditorMode(on);
}

void ChatEditor::updateModelCombo()
{
    const QList<ChatManager::ModelEntry> models = ChatManager::instance().models();
    const QString selected = ChatManager::instance().selectedModel();

    m_modelCombo->blockSignals(true);
    m_modelCombo->clear();
    // "No model": no model active; picking it (or clicking the selected
    // model in the Models menu) unloads the previous one and resets the
    // selection.
    m_modelCombo->addItem(Tr::tr("No model"), QString());
    // The "Human Editor" pseudo-model: a human types Markdown in a text
    // editor split next to the chat (the chat is a Markdown live preview).
    m_modelCombo->addItem(Tr::tr("Human Editor"),
                          QLatin1String(Constants::HUMAN_EDITOR_MODEL_ID));
    if (models.isEmpty()) {
        // Model list unavailable: show the current model from the server
        // props as a single entry.
        const QString name =
            FilePath::fromUserInput(ChatManager::instance().serverProps().model_path).fileName();
        m_modelCombo->addItem(name.isEmpty() ? QStringLiteral("model") : name);
    } else {
        for (const auto &m : models) {
            m_modelCombo->addItem(m.id, m.id);
            if (m.status == QLatin1String("loaded")) {
                // Loaded models are bold (the list updates live when a load
                // finishes).
                QFont font = m_modelCombo->font();
                font.setBold(true);
                m_modelCombo->setItemData(m_modelCombo->count() - 1, font, Qt::FontRole);
            }
        }
    }
    // A picked model not in the server's list (yet) stays selected,
    // unbolded like an unloaded one.
    int idx = m_modelCombo->findData(selected);
    if (idx < 0 && !selected.isEmpty()) {
        m_modelCombo->addItem(selected, selected);
        idx = m_modelCombo->count() - 1;
    }
    m_modelCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    m_modelCombo->blockSignals(false);
}

void ChatEditor::onHumanEditorReplyReady(const QString &convId)
{
    if (convId != m_viewingConvId) {
        // Not the conversation we display: drop the pending reply so it
        // does not linger and the input is not left in the "generating"
        // state.
        ChatManager::instance().abortHumanEditorMessage(convId);
        return;
    }

    // Seed the editor with the text the user just sent: it is the start of
    // the document, not the final one.
    ViewingChat chat = ChatManager::instance().getViewingChat(convId);
    QString seed;
    for (const Message &m : std::as_const(chat.messages))
        if (m.id == chat.conv.currNode)
            seed = m.content;

    openHumanEditorDocument(convId, /*msgId=*/0, seed);
}

void ChatEditor::openHumanEditorDocument(const QString &convId, qint64 msgId, const QString &text)
{
    // Open the "Human Editor" document as a regular text editor in a new
    // split next to the chat: the user edits like in any editor and saves
    // (Ctrl+S, or the "Send to Llama Chat" action) to commit the message.
    const int viewId = EditorManager::viewIdForEditor(this);
    if (viewId > 0)
        EditorManager::splitView(viewId, Qt::Horizontal);

    const QString uniqueId = msgId > 0
        ? (QStringLiteral("llamacpp-message-") + QString::number(msgId))
        : (QStringLiteral("llamacpp-reply-") + QString::number(QDateTime::currentMSecsSinceEpoch()));
    // The (throw-away) file path doubles as the document's identity; the
    // real content is passed separately and the tab shows a friendly name.
    const QString path = humanEditorFilePath(uniqueId);

    QString title = path;
    IEditor *editor = EditorManager::openEditorWithContents(
        Core::Constants::K_DEFAULT_TEXT_EDITOR_ID,
        &title,
        text.toUtf8(), // the actual document content
        uniqueId,
        EditorManager::OpenInOtherSplit);

    if (!editor) {
        // No editor could be opened: drop the pending reply so the input is
        // not left in the "generating" state.
        if (msgId <= 0)
            ChatManager::instance().abortHumanEditorMessage(convId);
        QFile::remove(path);
        return;
    }

    // openEditorWithContents() does not set the path on the document; a
    // file-less document would show a "Save As" dialog on save.
    editor->document()->setFilePath(FilePath::fromString(path));
    editor->document()->setPreferredDisplayName(
        msgId > 0 ? Tr::tr("Edit Message") : Tr::tr("Human Editor"));

    ChatManager::instance().registerHumanEditorSession(editor->document(),
                                                       editor,
                                                       convId,
                                                       msgId,
                                                       path);
}

void ChatEditor::onHumanEditorAborted(const QString &convId)
{
    if (convId == m_viewingConvId)
        m_input->setIsGenerating(false);
}

void ChatEditor::onMessageContentUpdated(const Message &msg)
{
    if (msg.convId != m_viewingConvId)
        return;

    for (ChatMessage *w : std::as_const(m_messageWidgets)) {
        if (w->message().id != msg.id)
            continue;
        w->message().content = msg.content;
        w->renderMarkdown(msg.content, true);
        w->messageCompleted(true);
        w->recomputeFixedHeight();
        break;
    }
}

void ChatEditor::onServerPropsUpdated()
{
    // Rebuild the thinking-level dropdown (entries, visibility, current
    // level) from the levels the server reports.
    updateThinkingMenu();

    removePropsWidget();

    if (m_messageWidgets.isEmpty() && !m_propsWidget)
        showWelcomeScreen();

    // Now that n_ctx is known, refresh the context-usage label
    if (m_messageWidgets.size() > 0 && !m_messageWidgets.last()->isUser()
        && !m_messageWidgets.last()->isTool()) {
        updateContextLabel(m_messageWidgets.last()->message());
    }
}

void ChatEditor::onDeleteMessageRequested(const Message &sentMsg)
{
    // \a sentMsg is owned by the sending ChatMessage widget, which a view
    // refresh during the (modal) confirmation below would delete.
    const Message msg = sentMsg;
    auto [userMessages, assistantMessages] = ChatManager::instance().getBranchStats(msg.convId,
                                                                                    msg.id);
    int totalMessages = userMessages + assistantMessages;
    if (totalMessages > 1) {
        QString warningText = Tr::tr("This will delete %1 messages including: %2 user messages and "
                                     "%3 assistant responses ...")
                                  .arg(totalMessages)
                                  .arg(userMessages)
                                  .arg(assistantMessages);

        if (QMessageBox::question(widget(), Tr::tr("Confirm Branch Deletion"), warningText)
            != QMessageBox::Yes) {
            return;
        }
    } else {
        if (QMessageBox::question(widget(),
                                  Tr::tr("Delete Message"),
                                  Tr::tr("Are you sure you want to delete this message?"))
            != QMessageBox::Yes) {
            return;
        }
    }

    ChatManager::instance().deleteMessageBranch(msg.convId, msg.id);
}

void ChatEditor::onMessageExtraUpdated(const Message &msg, const QList<QVariantMap> &newExtra)
{
    if (msg.convId != m_viewingConvId)
        return;

    auto it = std::find_if(m_messageWidgets.begin(),
                           m_messageWidgets.end(),
                           [this, msg](ChatMessage *cm) { return cm->message().id == msg.id; });
    if (it != m_messageWidgets.end()) {
        ChatMessage *w = *it;
        w->message().extra = newExtra;
        w->messageCompleted(true);
        // Apply the (grown) height in the same frame instead of waiting for
        // the queued documentSizeChanged fixup - avoids a one-frame jump
        // when the tool result appears.
        w->recomputeFixedHeight();
    }
}

void ChatEditor::updateSpeedLabel(const Message &msg)
{
    // Update the speed label (in the editor status bar) using the latest timings
    QString text;
    QString tooltip;
    bool hasData = false;

    // The thinking is separate, so "the model is generating" means content or
    // reasoning is present; only a wholly empty message is still processing.
    if (msg.content.isEmpty() && msg.reasoning.isEmpty() && msg.promptProgress.total > 0) {
        // processed includes the cached prefix, so exclude it on both sides
        // (like the llama.cpp web UI), or a cached prompt shows ~100% early.
        const int actualTotal = msg.promptProgress.total - msg.promptProgress.cache;
        const int actualDone = msg.promptProgress.processed - msg.promptProgress.cache;
        double percent = actualTotal > 0 ? (actualDone * 100.0) / actualTotal : 100.0;

        percent = qBound(0.0, percent, 100.0);

        // "X" is the lucide glyph for prompt processing (replaces the
        // plain "Processing:" prefix; see lucideGlyphLabelText).
        text = lucideGlyphLabelText(m_speedLabel, QLatin1Char('X'),
                                    QString::number(percent, 'f', 0) + QLatin1String("%"));

        tooltip = Tr::tr("<b>Prompt Processing:</b><br>"
                         "Total Tokens: %1<br>"
                         "Processed: %2<br>"
                         "Cached: %3<br>"
                         "Time: %4 ms")
                      .arg(msg.promptProgress.total)
                      .arg(msg.promptProgress.processed)
                      .arg(msg.promptProgress.cache)
                      .arg(msg.promptProgress.time_ms);
        hasData = true;
    } else if (!msg.content.isEmpty() || !msg.reasoning.isEmpty()) {
        const auto &t = msg.timings;
        if (t.predicted_n >= kMinTokensForSpeed && t.predicted_ms > 0 && t.prompt_ms > 0) {
            const qreal genTokensPerSec = t.predicted_n * 1000.0 / t.predicted_ms;
            // "T" is the lucide glyph for generation speed.
            text = lucideGlyphLabelText(m_speedLabel, QLatin1Char('T'),
                                        QString::number(genTokensPerSec, 'f', 1)
                                        + QLatin1String(" t/s"));

            tooltip = Tr::tr(
                "<b>Prompt:</b><br>Tokens: %1<br>Time: %2 ms<br>Speed: %3 t/s<br><br>"
                "<b>Generation:</b><br>Tokens: %4<br>Time: %5 ms<br>Speed: %6 t/s")
                          .arg(t.prompt_n)
                          .arg(t.prompt_ms)
                          .arg(t.prompt_n * 1000.0 / t.prompt_ms, 0, 'f', 1)
                          .arg(t.predicted_n)
                          .arg(t.predicted_ms)
                          .arg(genTokensPerSec, 0, 'f', 1);
            hasData = true;
        }
    }

    m_speedLabel->setVisible(hasData);
    if (hasData) {
        m_speedLabel->setText(text);
        m_speedLabel->setToolTip(tooltip);
    }
}

void ChatEditor::updateContextLabel(const Message &msg)
{
    const int maxCtx = ChatManager::instance().serverProps().n_ctx;

    // Context tokens = cached prefix + processed prompt + generated; prompt_n
    // alone is only the uncached delta and stays small in long chats.
    const auto &t = msg.timings;
    const double timingsTotal = t.cache_n + t.prompt_n + t.predicted_n;

    // Fall back to the live prompt-progress total during the prompt phase,
    // before any timing data has arrived.
    const int usedTokens = timingsTotal > 0
        ? static_cast<int>(timingsTotal)
        : msg.promptProgress.total;

    if (maxCtx <= 0 || usedTokens <= 0) {
        m_contextLabel->setVisible(false);
        return;
    }

    double percent = (usedTokens * 100.0) / maxCtx;
    percent = qBound(0.0, percent, 100.0);

    const QString percentStr = QString::number(percent, 'f', 0);

    m_contextLabel->setVisible(true);
    // "Q" is the lucide glyph for context usage (replaces "Context:",
    // "used" dropped); see lucideGlyphLabelText.
    m_contextLabel->setText(lucideGlyphLabelText(m_contextLabel, QLatin1Char('Q'),
                                                 percentStr + QLatin1String("%")));
    m_contextLabel->setToolTip(
        Tr::tr("Context: %1% used.<br>  %2 tokens from %3.")
            .arg(percentStr)
            .arg(QLocale().toString(usedTokens))
            .arg(QLocale().toString(maxCtx)));
}

void ChatEditor::updateTimeLabel()
{
    // Cumulative wall-clock time of the visible conversation: the stamped
    // turn times plus the in-flight turn's elapsed time (its turn_ms is
    // only known once the stream ends).
    qint64 total = 0;
    for (ChatMessage *cm : m_messageWidgets)
        total += cm->message().timings.turn_ms;
    const qint64 pendingStart = ChatManager::instance().pendingTurnStart(m_viewingConvId);
    if (pendingStart > 0)
        total += QDateTime::currentMSecsSinceEpoch() - pendingStart;

    const QString duration = formatDurationMs(total);
    // "S" is the lucide glyph for time; see lucideGlyphLabelText.
    m_timeLabel->setText(lucideGlyphLabelText(m_timeLabel, QLatin1Char('S'), duration));
    m_timeLabel->setToolTip(Tr::tr("Time: %1").arg(duration));
}

void ChatEditor::updateSteeringButton()
{
    const auto &chatManager = ChatManager::instance();
    const QStringList queued = chatManager.steeringQueue(m_viewingConvId);
    m_steeringButton->setVisible(!queued.isEmpty());
    if (queued.isEmpty())
        return;

    m_steeringButton->setText(Tr::tr("%1 queued").arg(queued.size()));

    // The menu only changes when the queue does (steeringQueueChanged)
    // or the conversation switches (refreshMessages), so rebuilding it
    // here keeps it in sync without an about-to-show hook.
    m_steeringMenu->clear();
    for (int i = 0; i < queued.size(); ++i) {
        const QString text = queued.at(i);
        const QString firstLine = text.section(QLatin1Char('\n'), 0, 0).trimmed();
        QString label = firstLine;
        if (label.size() > 60) {
            int cut = 60;
            // Don't split a surrogate pair (e.g. an emoji) in half - the
            // orphaned high surrogate would render as a broken glyph.
            if (label.at(cut - 1).isHighSurrogate() && label.at(cut).isLowSurrogate())
                --cut;
            label = label.left(cut) + QStringLiteral("...");
        }
        auto *action = m_steeringMenu->addAction(
            Utils::Icon::fromTheme(QLatin1String("SP.TrashIcon")),
            Tr::tr("Remove \"%1\"").arg(label));
        action->setStatusTip(text);
        action->setToolTip(Tr::tr("Remove the queued message (it will not be sent)"));
        connect(action, &QAction::triggered, this, [this, i] {
            ChatManager::instance().removeSteeringMessage(m_viewingConvId, i);
        });
    }
}

void ChatEditor::scrollToBottom()
{
    // Pin the viewport to the bottom; call only for user-initiated actions,
    // never for streamed data (the AutoScrollArea follows on its own).
    m_scrollArea->followToBottom();
}

class ChatEditorFactory final : public IEditorFactory
{
public:
    ChatEditorFactory()
    {
        setId(Constants::LLAMACPP_VIEWER_ID);
        setDisplayName(Tr::tr("LlamaCpp Chat Editor"));
        setMimeTypes({Constants::LLAMACPP_CHAT_MIME_TYPE});
        setEditorCreator([] { return new ChatEditor; });
    }

    static void registerFileIcon();
};

void ChatEditorFactory::registerFileIcon()
{
    // Register the llama icon for the .llama suffix; fall back to a direct suffix overlay.
    const MimeType mime = Utils::mimeTypeForName(Constants::LLAMACPP_CHAT_MIME_TYPE);
    if (mime.suffixes().contains(QLatin1String("llama"))) {
        FileIconProvider::registerIconForMimeType(LLAMACPP_ICON.icon(),
                                                  QString(Constants::LLAMACPP_CHAT_MIME_TYPE));
    } else {
        FileIconProvider::registerIconOverlayForSuffix(
            QStringLiteral(":/images/llama.png"), QStringLiteral("llama"));
    }
}

void setupChatEditor()
{
    static ChatEditorFactory theChatEditorFactory;
    ChatEditorFactory::registerFileIcon();
}

} // namespace LlamaCpp

#include "llamachateditor.moc"
