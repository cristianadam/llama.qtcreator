#include <QAbstractTextDocumentLayout>
#include <QAction>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QProcess>
#include <QRegularExpression>
#include <QScrollArea>
#include <QTemporaryFile>
#include <QToolButton>
#include <QVBoxLayout>

#include <coreplugin/editormanager/editormanager.h>
#include <coreplugin/editormanager/ieditor.h>
#include <coreplugin/editormanager/ieditorfactory.h>
#include <coreplugin/icore.h>
#include <coreplugin/messagemanager.h>
#include <projectexplorer/buildconfiguration.h>
#include <utils/filepath.h>
#include <utils/fsengine/fileiconprovider.h>
#include <utils/theme/theme.h>

#include "llamachatmessage.h"
#include "llamamarkdownwidget.h"
#include "llamahtmlexporter.h"
#include "llamatheme.h"
#include "llamathinkingsectionparser.h"
#include "llamatr.h"
#include "tools/factory.h"
#include "tools/tool.h"

using namespace Core;
using namespace ProjectExplorer;
using namespace Utils;

namespace LlamaCpp {

ChatMessage::ChatMessage(const Message &msg,
                         const QVector<qint64> &siblingLeafIds,
                         int siblingIdx,
                         QWidget *parent,
                         bool completed)
    : QWidget(parent)
    , m_msg(msg)
    , m_siblingLeafIds(siblingLeafIds)
    , m_siblingIdx(siblingIdx)
    , m_isUser(msg.role == "user")
    , m_isTool(msg.role == "tool")
    , m_humanEditor(!m_isUser && !m_isTool && ChatManager::instance().isHumanEditor())
{
    setObjectName("ChatMessage");

    if (!m_msg.extra.isEmpty()) {
        for (const QVariantMap &e : std::as_const(m_msg.extra)) {
            if (e.contains("tool_calls"))
                m_haveToolCalls = true;
        }
    }

    buildUI();

    if (completed)
        renderMarkdown(m_msg.content, true);
    else
        // Still streaming: do not finish() the parser, or the first chunk
        // becomes a stable block and later chunks render as new paragraphs.
        renderMarkdown(m_msg.content, false);

    // Update the fixed height on document size changes (details toggle,
    // streaming); queued so the layout has recalculated before we read it.
    connect(m_markdownLabel->document()->documentLayout(),
            &QAbstractTextDocumentLayout::documentSizeChanged,
            this,
            &ChatMessage::updateFixedHeight,
            Qt::QueuedConnection);
}

void ChatMessage::buildUI()
{
    m_mainLayout = new QVBoxLayout(this);
    m_mainLayout->setContentsMargins(10, 0, 10, 0);
    // Spacing between label and action row (all message types).  Gives
    // visual breathing room so the bubble background does not touch the
    // buttons.
    m_mainLayout->setSpacing(8);

    // Parent the label directly to ChatMessage - no intermediate bubble
    // widget.  This eliminates nested-layout height-for-width caching
    // issues that were causing messages to be clamped at wrong heights.
    m_markdownLabel = new MarkdownLabel(this);
    connect(m_markdownLabel, &MarkdownLabel::copyToClipboard, this, &ChatMessage::onCopyToClipboard);

    // Seed the renderer's diagram cache with the SVGs persisted with this
    // message (Message.extra), so a reopened conversation shows mermaid
    // diagrams and math immediately, without re-running the render engines.
    for (const QVariantMap &e : std::as_const(m_msg.extra)) {
        if (e.value("type").toString() != QLatin1String("diagram"))
            continue;
        MarkdownRenderer::DiagramSvg svg;
        svg.svg = QByteArray::fromBase64(e.value("svg").toString().toLatin1());
        svg.context = e.value("context").toString();
        svg.width = e.value("width").toDouble();
        svg.height = e.value("height").toDouble();
        m_markdownLabel->seedDiagramCache(e.value("key").toString(), svg);
    }
    connect(m_markdownLabel, &MarkdownRenderer::diagramRendered,
            this, &ChatMessage::onDiagramRendered);

    m_markdownLabel->setObjectName(m_isUser ? "BubbleUser"
                                            : (m_isTool ? "BubbleTool" : "BubbleAssistant"));
    m_markdownLabel->setContentsMargins(m_isUser ? QMargins(10, 10, 10, 10) : QMargins(0, 0, 0, 0));
    m_markdownLabel->installEventFilter(this);

    // Align the label to the right for user messages, left for others.
    Qt::Alignment labelAlign = m_isUser ? Qt::AlignRight : Qt::AlignLeft;

    m_actionLayout = new QHBoxLayout;
    m_actionLayout->setAlignment(m_isUser ? Qt::AlignRight : Qt::AlignLeft);
    m_actionLayout->setContentsMargins(0, 0, 0, 0);
    m_actionLayout->setSpacing(4);  // space between action buttons

    if (m_isUser && !m_msg.extra.isEmpty()) {
        m_attachedFiles = new QToolButton(this);
        m_attachedFiles->setText("G");
        m_attachedFiles->setToolTip(Tr::tr("Attached files"));
        m_actionLayout->addWidget(m_attachedFiles);

        QMenu *menu = new QMenu(m_attachedFiles);
        for (const QVariantMap &e : m_msg.extra) {
            if (e.value("type").toString() == "textFile") {
                const QString fileName = e.value("name").toString();
                const QByteArray content = e.value("content").toByteArray();

                FilePath file = FilePath::fromString(fileName);
                const QIcon icon = FileIconProvider::icon(file);
                auto action = menu->addAction(icon, fileName);

                connect(action, &QAction::triggered, this, [file, content](bool /*triggered*/) {
                    QString title = file.fileName();
                    EditorFactories factories = IEditorFactory::preferredEditorTypes(file);
                    if (factories.isEmpty())
                        return;
                    auto editor = EditorManager::openEditorWithContents(factories.first()->id(),
                                                                        &title,
                                                                        content);
                });
                action->setIconVisibleInMenu(true);
            } else if (e.value("type").toString() == "imageFile") {
                const QString fileName = e.value("name").toString();
                const QString base64Url = e.value("base64Url").toString();
                const QByteArray content = QByteArray::fromBase64(
                    base64Url.split(',').last().toUtf8());

                FilePath file = FilePath::fromString(fileName);
                const QIcon icon = FileIconProvider::icon(file);
                auto action = menu->addAction(icon, fileName);

                connect(action, &QAction::triggered, this, [content, fileName](bool /*triggered*/) {
                    QTemporaryFile tmpFile;
                    tmpFile.setFileName(QDir::tempPath() + "/" + fileName);
                    if (tmpFile.open()) {
                        tmpFile.write(content);
                        tmpFile.flush();
                        tmpFile.close();
                        QDesktopServices::openUrl(QUrl::fromLocalFile(tmpFile.fileName()));
                    }
                });
                action->setIconVisibleInMenu(true);
            } else if (e.value("type").toString() == "audioFile") {
                const QString fileName = e.value("name").toString();
                const QString base64Url = e.value("base64Url").toString();
                const QByteArray content = QByteArray::fromBase64(
                    base64Url.split(',').last().toUtf8());

                FilePath file = FilePath::fromString(fileName);
                const QIcon icon = FileIconProvider::icon(file);
                auto action = menu->addAction(icon, fileName);

                connect(action, &QAction::triggered, this, [content, fileName](bool /*triggered*/) {
                    QTemporaryFile tmpFile;
                    tmpFile.setFileName(QDir::tempPath() + "/" + fileName);
                    if (tmpFile.open()) {
                        tmpFile.write(content);
                        tmpFile.flush();
                        tmpFile.close();
                        QDesktopServices::openUrl(QUrl::fromLocalFile(tmpFile.fileName()));
                    }
                });
                action->setIconVisibleInMenu(true);
            }
        }
        m_attachedFiles->setMenu(menu);

        connect(m_attachedFiles, &QToolButton::clicked, m_attachedFiles, &QToolButton::showMenu);
    }

    m_prevButton = new QToolButton(this);
    m_prevButton->setText("C");
    m_prevButton->setToolTip(Tr::tr("Go to previous message"));
    connect(m_prevButton, &QToolButton::clicked, this, &ChatMessage::onPrevSiblingClicked);

    m_siblingLabel = new QLabel(this);

    m_nextButton = new QToolButton(this);
    m_nextButton->setText("D");
    m_nextButton->setToolTip(Tr::tr("Go to next message"));
    connect(m_nextButton, &QToolButton::clicked, this, &ChatMessage::onNextSiblingClicked);
    m_actionLayout->addWidget(m_prevButton);
    m_actionLayout->addWidget(m_siblingLabel);
    m_actionLayout->addWidget(m_nextButton);

    updateUI();

    if (m_isUser) {
        m_editButton = new QToolButton(this);
        m_editButton->setText("H");
        m_editButton->setToolTip(Tr::tr("Edit the message"));
        connect(m_editButton, &QToolButton::clicked, this, &ChatMessage::onEditClicked);
        m_actionLayout->addWidget(m_editButton);
    } else {
        // "Human Editor" mode: assistant messages are edited in place in
        // the split text editor (the whole message, not a re-send).
        m_editButton = new QToolButton(this);
        m_editButton->setText("H");
        m_editButton->setToolTip(Tr::tr("Edit the message in the Markdown editor"));
        m_editButton->setVisible(m_humanEditor && !m_haveToolCalls);
        connect(m_editButton, &QToolButton::clicked, this, &ChatMessage::onEditClicked);
        m_actionLayout->addWidget(m_editButton);

        m_regenButton = new QToolButton(this);
        m_regenButton->setText("A");
        m_regenButton->setToolTip(Tr::tr("Re-generate the answer"));
        m_regenButton->setVisible(!m_haveToolCalls);
        connect(m_regenButton, &QToolButton::clicked, this, &ChatMessage::onRegenerateClicked);
        m_actionLayout->addWidget(m_regenButton);
    }

    m_copyButton = new QToolButton(this);
    m_copyButton->setText("E");
    m_copyButton->setToolTip(Tr::tr("Copy the message to clipboard"));
    m_copyButton->setVisible(!m_haveToolCalls);
    QMenu *copyMenu = new QMenu(m_copyButton);
    connect(copyMenu->addAction(Tr::tr("Copy verbatim")),
            &QAction::triggered, this, &ChatMessage::onCopyClicked);
    connect(copyMenu->addAction(Tr::tr("Copy HTML")),
            &QAction::triggered, this, &ChatMessage::onCopyAsHtmlClicked);
    m_copyButton->setMenu(copyMenu);
    m_copyButton->setPopupMode(QToolButton::InstantPopup);
    m_actionLayout->addWidget(m_copyButton);

    m_deleteButton = new QToolButton(this);
    m_deleteButton->setText("K");
    m_deleteButton->setToolTip(Tr::tr("Delete this message"));
    m_deleteButton->setVisible(!m_haveToolCalls);
    connect(m_deleteButton, &QToolButton::clicked, this, &ChatMessage::onDeleteClicked);
    m_actionLayout->addWidget(m_deleteButton);

    // Add label and action row directly - no intermediate bubble widget.
    m_mainLayout->addWidget(m_markdownLabel, 0, labelAlign);
    m_mainLayout->addLayout(m_actionLayout);

    // Tool messages that edited or created a file offer "Go to source"
    // in their context menu (recomputed when the menu opens).
    if (m_isTool) {
        m_markdownLabel->setContextMenuContributor([this](QMenu *menu) {
            const QVector<SourceLocation> locations = sourceLocations();
            if (locations.isEmpty())
                return;
            menu->addSeparator();
            const auto addAction = [this, menu](const QString &text, const SourceLocation &loc,
                                                bool newSplit) {
                connect(menu->addAction(text),
                        &QAction::triggered,
                        this,
                        [this, loc, newSplit]() { openSourceLocation(loc, newSplit); });
            };
            if (locations.size() == 1) {
                const SourceLocation &loc = locations.first();
                addAction(Tr::tr("Go to source"), loc, false);
                addAction(Tr::tr("Go to source in new split"), loc, true);
            } else {
                // Several changed lines: list them under each variant.
                QMenu *plain = menu->addMenu(Tr::tr("Go to source"));
                QMenu *split = menu->addMenu(Tr::tr("Go to source in new split"));
                for (const SourceLocation &loc : std::as_const(locations)) {
                    const QString label = sourceLocationLabel(loc);
                    connect(plain->addAction(label),
                            &QAction::triggered,
                            this,
                            [this, loc]() { openSourceLocation(loc, false); });
                    connect(split->addAction(label),
                            &QAction::triggered,
                            this,
                            [this, loc]() { openSourceLocation(loc, true); });
                }
            }
        });
    }

    applyStyleSheet();

    setVisible(!shouldCollapse());
}

void ChatMessage::resizeEvent(QResizeEvent *ev)
{
    const int minWidth = qMin(m_markdownLabel->minimumWidth(),
                              qMax(m_markdownLabel->minimumWidth(), int(width() * 0.9)));
    m_markdownLabel->setMinimumWidth(m_msg.role == "user" ? minWidth : int(width() * 0.9));
}

bool ChatMessage::eventFilter(QObject *obj, QEvent *event)
{
    if (event->type() == QEvent::KeyPress) {
        QKeyEvent *keyEvent = static_cast<QKeyEvent *>(event);
        if (keyEvent->modifiers() == Qt::ControlModifier && (keyEvent->key() == Qt::Key_C)) {
            QLabel *label = qobject_cast<QLabel *>(obj);
            if (label) {
                QString selectedText = label->selectedText();
                // replace the unicode line separator with a newline
                selectedText.replace("\u2028", "\n");
                QGuiApplication::clipboard()->setText(selectedText);
                return true;
            }
        }
    }

    return QWidget::eventFilter(obj, event);
}

void ChatMessage::renderMarkdown(const QString &text, bool forceUpdate)
{
    if (forceUpdate)
        m_markdownLabel->invalidate();

    QString markdown;
    if (m_isTool) {
        markdown = getToolUsageAndResult();
    } else if (!m_isUser && !m_msg.reasoning.trimmed().isEmpty()) {
        // Collapsible thinking block in front of the reply; the spinner stops
        // as soon as visible content (text or a tool call) arrives.
        const bool thinkingFinished = forceUpdate || !text.isEmpty();
        markdown = ThinkingSectionParser::formatThinkingHtml(m_msg.reasoning, thinkingFinished)
                   + QLatin1String("\n\n") + text;
    } else {
        markdown = text;
    }
    m_markdownLabel->setMarkdown(markdown, forceUpdate);
}

void ChatMessage::messageCompleted(bool completed)
{
    // The message's extra may have changed in place (e.g. an assistant
    // message just gained tool_calls on commit), so refresh the state.
    m_haveToolCalls = false;
    for (const QVariantMap &e : std::as_const(m_msg.extra)) {
        if (e.contains("tool_calls"))
            m_haveToolCalls = true;
    }

    if (!m_isUser && !m_isTool) {
        // Normal assistant - show buttons only when the answer is finished.
        m_completed = completed;
        m_regenButton->setVisible(completed && !haveToolCalls());
        m_copyButton->setVisible(completed && !haveToolCalls());
        m_deleteButton->setVisible(completed && !haveToolCalls());
        m_editButton->setVisible(completed && !haveToolCalls() && m_humanEditor);

        renderMarkdown(m_msg.content, completed);
    } else if (m_isTool) {
        renderMarkdown(m_msg.content, true);
    }

    setVisible(!shouldCollapse());
}

bool ChatMessage::shouldCollapse() const
{
    if (m_isUser || m_isTool)
        return false;

    bool hasToolCalls = false;
    for (const QVariantMap &e : std::as_const(m_msg.extra)) {
        if (e.contains("tool_calls")) {
            hasToolCalls = true;
            break;
        }
    }

    // Hide a tool-call-only assistant bubble (no text and no thinking of its own)
    // so the tool bubble replaces it; never collapses while pending.
    return hasToolCalls && m_msg.content.trimmed().isEmpty()
           && m_msg.reasoning.trimmed().isEmpty();
}

bool ChatMessage::isUser() const
{
    return m_isUser;
}

void ChatMessage::setHumanEditorMode(bool on)
{
    m_humanEditor = on;
    if (m_editButton && !m_isUser)
        m_editButton->setVisible(on && m_completed && !haveToolCalls());
}

void ChatMessage::applyStyleSheet()
{
    setAttribute(Qt::WA_StyledBackground, true);

    setStyleSheet(replaceThemeColorNamesWithRGBNames(R"(
        QTextBrowser#BubbleUser {
            background: Token_Background_Muted;
            border-radius: 8px;
            padding: 4px 4px;
        }
        QTextBrowser#BubbleAssistant {
            background: Token_Background_Default;
            border-radius: 8px;
            padding: 4px 4px;
        }
        QTextBrowser#BubbleTool {
            background: Token_Background_Default;
            border-radius: 8px;
        }

        QToolButton {
            background: none;
            border: none;
            font-family: lucideicons_outline;
            font-size: 14px;
            padding: 4px -2px;
        }
        QToolButton:hover {
            font-size: 16px;
        }
        QToolButton::menu-indicator {
            image: none;
        }

        QMenu {
            background-color: Token_Background_Muted;
            border-radius: 8px;
            padding: 4px;
        }

        QMenu::item {
            padding: 2px 2px;
            border-radius: 6px;
        }

        QMenu::item:selected {
            background-color: Token_Foreground_Muted;
        }
    )"));
}

namespace {

// The tool-result related parts of a message's extra array, shared by the
// tool bubble rendering and the context menu's "Go to source" extraction.
struct ParsedToolExtras
{
    QString functionResult;
    QString toolStatus; // "success" / "failed", empty while the tool runs
    QString liveOutput; // tail of the output while the tool is still running
    QStringList imageUrls; // image attachments of the result (read_file)
};

ParsedToolExtras parseToolExtras(const QList<QVariantMap> &extra)
{
    ParsedToolExtras out;
    for (const QVariantMap &e : extra) {
        if (e.contains("tool_result")) {
            const QJsonObject result = e.value("tool_result").toJsonObject();
            if (!result.isEmpty()) {
                out.functionResult = toolResultText(result.value("content"));
                // Image content parts (read_file on an image) are shown
                // in the expanded tool call.
                const QJsonValue content = result.value("content");
                if (content.isArray()) {
                    for (const QJsonValue &part : content.toArray()) {
                        const QJsonObject obj = part.toObject();
                        if (obj.value("type").toString() == QLatin1String("image_url")) {
                            const QString url
                                = obj.value("image_url").toObject().value("url").toString();
                            if (url.startsWith(QLatin1String("data:image/")))
                                out.imageUrls << url;
                        }
                    }
                }
            }
        }
        if (e.contains("tool_status"))
            out.toolStatus = e.value("tool_status").toString();
        if (e.contains("tool_live_output"))
            out.liveOutput = e.value("tool_live_output").toString();
    }
    return out;
}

} // namespace

QString ChatMessage::getToolUsageAndResult() const
{
    const ToolCallInfo call = toolCallInfoForMessage(m_msg.extra);
    const QString functionName = call.name;
    const QString argumentsJson = call.argumentsJson;
    const ParsedToolExtras extras = parseToolExtras(m_msg.extra);
    QString functionResult = extras.functionResult;
    const QString &toolStatus = extras.toolStatus;
    const QString &liveOutput = extras.liveOutput; // tail of the output while the tool is still running
    const QStringList &imageUrls = extras.imageUrls; // image attachments of the result (read_file)

    // If there is no tool call at all we simply return an empty string.
    if (functionName.isEmpty())
        return {};

    const QJsonDocument argDoc = QJsonDocument::fromJson(argumentsJson.toUtf8());
    const QJsonObject args = argDoc.object();

    // No need for a newline for the result
    if (functionResult.endsWith("\n"))
        functionResult.chop(1);

    std::unique_ptr<Tool> tool = ToolFactory::instance().create(functionName);
    if (!tool) {
        // Fallback - unknown tool, keep the old behaviour
        const QString fallbackSummary = QStringLiteral("%1").arg(functionName);
        const QString fallbackDetails = QStringLiteral("**Result:**\n```\n%1\n```")
                                            .arg(functionResult);
        return QString("<details><summary>%1</summary>\n\n%2\n</details>\n")
            .arg(fallbackSummary, fallbackDetails);
    }

    QString statusIconHtml;
    if (toolStatus.isEmpty()) {
        statusIconHtml = "<img src=\"spinner://tool\" style=\"vertical-align: middle;\"/>";
    } else if (toolStatus == "success") {
        statusIconHtml = replaceThemeColorNamesWithRGBNames(
            "<span style=\"font-family: lucideicons_outline; color: "
            "Token_Notification_Success_Default\">R</span>");
    } else {
        statusIconHtml = replaceThemeColorNamesWithRGBNames(
            "<span style=\"font-family: lucideicons_outline; color: "
            "Token_Notification_Danger_Default\">J</span>");
    }

    QString summaryText;
    if (toolStatus.isEmpty()) {
        // Still running - show the same text the streaming "Preparing ..."
        // line used, so the tool bubble reads as the same line continuing
        // in place rather than a brand-new block appearing.
        summaryText = tool->streamingSummary(argumentsJson);
        if (summaryText.isEmpty())
            summaryText = tool->oneLineSummary(args);
        summaryText += QStringLiteral(" ...");
        if (!liveOutput.trimmed().isEmpty()) {
            // Live tail of the output (e.g. a running bash command): the
            // last few lines, like the preview of a finished call.
            const int maxLines = toolPreviewLineCount();
            const QStringList lines = liveOutput.split(QLatin1Char('\n'));
            QString tail = lines.size() > maxLines
                    ? lines.mid(lines.size() - maxLines).join(QLatin1Char('\n'))
                    : liveOutput;
            const int maxChars = previewCharLimit(maxLines);
            if (tail.size() > maxChars)
                tail = tail.left(maxChars - 3) + QStringLiteral("...");
            summaryText += QStringLiteral("\n\n") + codeFence(tail, QStringLiteral("terminal"));
        }
    } else {
        summaryText = tool->oneLineSummary(args);
        // Show a few lines of the outcome directly in the summary, like pi
        // and opencode do on collapsed tool calls, so the result is visible
        // without expanding the details.
        const bool ok = toolStatus == QLatin1String("success");
        const QString preview = tool->summaryPreview(args, functionResult, ok);
        if (!preview.isEmpty())
            summaryText += QStringLiteral("\n\n") + preview;
    }
    const QString summary = statusIconHtml + "&nbsp;" + summaryText;

    // Attached images (read_file on an image) in the expanded view; the text
    // part is already the summary preview, so the details show only the picture.
    QString details;
    if (imageUrls.isEmpty())
        details = tool->detailsMarkdown(args, functionResult,
                                        toolStatus == QLatin1String("success"));
    for (const QString &url : imageUrls)
        details += QStringLiteral("\n\n![%1](%2)").arg(Tr::tr("Image"), url);

    return QString("<details data-tool=\"true\"><summary>%1</summary>\n\n%2\n</details>\n").arg(summary, details);
}

bool ChatMessage::haveToolCalls() const
{
    return m_haveToolCalls;
}

bool ChatMessage::isTool() const
{
    return m_isTool;
}

QVector<SourceLocation> ChatMessage::sourceLocations() const
{
    if (!m_isTool)
        return {};

    const ToolCallInfo call = toolCallInfoForMessage(m_msg.extra);
    if (call.name.isEmpty())
        return {};

    const ParsedToolExtras extras = parseToolExtras(m_msg.extra);

    const QJsonDocument argDoc = QJsonDocument::fromJson(call.argumentsJson.toUtf8());
    const QJsonObject args = argDoc.object();

    std::unique_ptr<Tool> tool = ToolFactory::instance().create(call.name);
    if (!tool)
        return {};
    return tool->sourceLocations(args, extras.functionResult,
                                 extras.toolStatus == QLatin1String("success"));
}

void ChatMessage::openSourceLocation(const SourceLocation &loc, bool newSplit) const
{
    if (loc.file.isEmpty())
        return;
    // The file may be gone by the time the menu is used (e.g. deleted by a
    // later tool call); opening it would create an empty editor.
    if (!loc.file.exists())
        return;
    const Utils::Link link(loc.file, loc.line, 1);
    const Core::EditorManager::OpenEditorFlags flags = newSplit
            ? Core::EditorManager::OpenInOtherSplit
            : Core::EditorManager::NoFlags;
    Core::EditorManager::openEditorAt(link, Utils::Id(), flags);
}

QString ChatMessage::sourceLocationLabel(const SourceLocation &loc)
{
    // fileName alone is ambiguous for same-named files in different
    // directories, so one parent directory is included when there is one.
    QString label = loc.file.fileNameWithPathComponents(2);
    label += QLatin1Char(':') + QString::number(loc.line);
    return label;
}

void ChatMessage::setSiblingIdx(int newSiblingIdx)
{
    m_siblingIdx = newSiblingIdx;
}

void ChatMessage::setSiblingLeafIds(const QVector<qint64> &newSiblingLeafIds)
{
    m_siblingLeafIds = newSiblingLeafIds;
    updateUI();
}

void ChatMessage::onCopyClicked()
{
    QGuiApplication::clipboard()->setText(m_msg.content);
}

void ChatMessage::onCopyAsHtmlClicked()
{
    const QString html = HtmlExporter::messageHtml(m_msg);
    if (html.isEmpty())
        return;
    // Rich targets (browsers, editors, ...) get the styled document; plain-text
    // targets fall back to the Markdown source.
    QMimeData *md = new QMimeData;
    md->setHtml(html);
    md->setText(m_msg.content);
    QGuiApplication::clipboard()->setMimeData(md);
}

void ChatMessage::onEditClicked()
{
    emit editRequested(m_msg);
}

void ChatMessage::onRegenerateClicked()
{
    emit regenerateRequested(m_msg);
}

void ChatMessage::onPrevSiblingClicked()
{
    int index = m_siblingIdx - 1; // 1 based
    if (index > 0)
        emit siblingChanged(m_siblingLeafIds[index - 1]);
}

void ChatMessage::onNextSiblingClicked()
{
    int index = m_siblingIdx - 1; // 1 based
    if (index < m_siblingLeafIds.size() - 1)
        emit siblingChanged(m_siblingLeafIds[index + 1]);
}

void ChatMessage::onCopyToClipboard(const QString &verbatimCode, const QString &highlightedCode)
{
    QMimeData *md = new QMimeData;
    md->setText(verbatimCode);
    md->setHtml("<pre><code>" + highlightedCode + "</code></pre>");
    QGuiApplication::clipboard()->setMimeData(md);
}

void ChatMessage::onDeleteClicked()
{
    emit deleteRequested(m_msg);
}

void ChatMessage::updateUI()
{
    // Tool messages are strictly sequential (one per tool call/result); the
    // left/right sibling navigation is only meaningful for user and
    // assistant messages that have regenerated variants.
    const bool showSiblingNav = !m_isTool && m_siblingLeafIds.size() > 1;

    m_siblingLabel->setText(QString("%1/%2").arg(m_siblingIdx).arg(m_siblingLeafIds.size()));
    m_prevButton->setEnabled(m_siblingIdx > 1);
    m_nextButton->setEnabled(m_siblingIdx < m_siblingLeafIds.size());

    m_prevButton->setVisible(showSiblingNav);
    m_siblingLabel->setVisible(showSiblingNav);
    m_nextButton->setVisible(showSiblingNav);
}

void ChatMessage::updateFixedHeight()
{
    // When the document size changes (details toggle, streaming), update
    // our fixed height so the layout picks up the new size.
    recomputeFixedHeight();
}

void ChatMessage::onDiagramRendered(const QString &key, const MarkdownRenderer::DiagramSvg &svg)
{
    if (m_msg.id < 0)
        return;

    QVariantMap entry;
    entry[QStringLiteral("type")] = QLatin1String("diagram");
    entry[QStringLiteral("key")] = key;
    entry[QStringLiteral("context")] = svg.context;
    entry[QStringLiteral("svg")] = QString::fromLatin1(svg.svg.toBase64());
    entry[QStringLiteral("width")] = svg.width;
    entry[QStringLiteral("height")] = svg.height;

    // Queued: the signal fires mid document-edit (inside the renderer's
    // feed()), and persisting can re-enter the render through
    // messageExtraUpdated - that must not happen inside the edit block.
    QMetaObject::invokeMethod(this,
                              [this, entry] {
                                  ChatManager::instance().saveDiagramSvg(m_msg, entry);
                              },
                              Qt::QueuedConnection);
}

void ChatMessage::recomputeFixedHeight()
{
    if (!m_mainLayout || !m_markdownLabel)
        return;

    QTextDocument *doc = m_markdownLabel->document();
    if (!doc)
        return;

    // Do not bake in a height derived from a document that has not yet been
    // laid out at a real width - at width 0 the wrapping (and hence the
    // height) is degenerate.
    if (doc->textWidth() <= 0)
        return;

    const int docH = qRound(doc->size().height());
    // Add contents margins, the bubble stylesheet padding (not in the document
    // size), layout spacing and the action row height; missing any clipped it.
    const int lastCodeBlockAdj = 2;
    const int marginAdj = m_markdownLabel->contentsMargins().top()
            + m_markdownLabel->contentsMargins().bottom() + lastCodeBlockAdj;
    const int actionRowH = m_actionLayout ? m_actionLayout->sizeHint().height() : 0;
    setFixedHeight(docH + marginAdj + m_mainLayout->spacing() + actionRowH);
}

} // namespace LlamaCpp
