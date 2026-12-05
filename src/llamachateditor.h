#pragma once
#include <QElapsedTimer>
#include <QPoint>
#include <QPointer>
#include <QSet>
#include <QVector>

#include <coreplugin/editormanager/ieditor.h>
#include <texteditor/textdocument.h>

#include "autoscrollarea.h"
#include "llamatypes.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QActionGroup;
class QMenu;
class QPushButton;
class QTimer;
class QToolButton;
class QVBoxLayout;

namespace TextEditor {
class IDocument;
}

namespace Core {
class FindToolBarPlaceHolder;
}

namespace LlamaCpp {

class ChatEditorFindSupport;
class ChatInput;
class ChatMessage;
class MarkdownLabel;
struct ToolCall;

class ChatEditor : public Core::IEditor
{
    Q_OBJECT
public:
    ChatEditor();
    ~ChatEditor();

    Core::IDocument *document() const override;
    QWidget *toolBar() override;

    bool isDesignModePreferred() const override;

    void refreshMessages(const QVector<Message> &messages,
                         qint64 leafNodeId,
                         bool pinToBottom = true);
    // Explicitly set message row heights to bypass Qt's heightForWidth caching
    // which causes long messages to be clamped at wrong heights.
    void fixMessageHeights();
    void scrollToBottom();

    // Font zoom (LlamaSettings::chatFontZoom); applies to all open chat
    // editors. \a indicatorWidget shows the "Zoom: NN%" indicator, or the focused editor when null.
    static void zoomFont(int direction, QWidget *indicatorWidget = nullptr);
    static void resetFontZoom(QWidget *indicatorWidget = nullptr);
    QWidget *displayServerProps();
    void createFollowUpWidget(const QString &convId,
                              qint64 leafNodeId,
                              const QStringList &questions);

    // Accessors used by ChatEditorFindSupport (the Core::IFindSupport that
    // backs the in-chat "Find" bar, see llamachateditor.cpp).
    const QVector<ChatMessage *> &messageWidgets() const { return m_messageWidgets; }
    AutoScrollArea *scrollArea() const { return m_scrollArea; }
    QWidget *messageContainer() const { return m_messageContainer; }

public slots:
    void onMessageAppended(const LlamaCpp::Message &msg, qint64 pendingId);
    void onPendingMessageChanged(const LlamaCpp::Message &pm);
    void onSendRequested(const QString &text, const QList<QVariantMap> &extra);
    // \a fromKey is true when the stop was triggered by the Escape key
    // rather than the stop button; stopping a running task (sub-agent)
    // conversation then asks for confirmation first.
    void onStopRequested(bool fromKey);
    void onEditRequested(const LlamaCpp::Message &msg);
    void onEditingCancelled();
    void onRegenerateRequested(const LlamaCpp::Message &msg);
    void onSiblingChanged(qint64 siblingId);
    void onServerPropsUpdated();
    void onModelsUpdated();
    // Byte progress of a load-triggered server download of the selected model;
    // shown next to the model combo while the model is loading.
    void onModelDownloadProgress(const QString &modelId, qint64 done, qint64 total);
    // Load stage progress (text/mmproj/spec model, 0..1) of the selected model.
    void onModelLoadProgress(const QString &modelId, const QStringList &stages,
                             const QString &current, double value);
    void onDeleteMessageRequested(const LlamaCpp::Message &msg);

    void onMessageExtraUpdated(const LlamaCpp::Message &msg, const QList<QVariantMap> &newExtra);
    void onHumanEditorReplyReady(const QString &convId);
    void onHumanEditorAborted(const QString &convId);
    void onMessageContentUpdated(const LlamaCpp::Message &msg);

private:
    void updateSpeedLabel(const Message &msg);
    void updateContextLabel(const Message &msg);
    void updateTimeLabel();
    //! Shows/hides the "queued messages" popup button (mid-run steering)
    //! and rebuilds its menu (one removable entry per queued message).
    void updateSteeringButton();
    // Pre-wrap a freshly created message's document at its final label width
    // so its first size hint is already correct (call before adding the
    // widget to m_messageWidgets / the layout).
    void preWrapDocument(ChatMessage *w);
    // Re-renders this editor's conversation at the current font zoom, keeping
    // the scroll position (called by zoomFont()/resetFontZoom(), debounced).
    void applyFontZoom();
    // Shows the fading "Zoom: NN%" indicator on \a widget (or the focused
    // chat editor when \a widget is null), like the text editor and the
    // markdown browser do.
    static void showZoomIndicator(QWidget *widget, int zoom);
    void syncThinkingLevel();
    // Rebuilds the thinking-level menu from the active model's levels; also
    // called from the constructor (the props may arrive before the editor exists).
    void updateThinkingMenu();
    void updateModelCombo();
    // Shows/hides the model progress label from the selected model's status
    // and the last load-triggered download progress.
    void updateModelProgressLabel();
    // Drops the cached progress samples (they belong to another model or the
    // model is no longer loading).
    void resetModelProgressSamples();
    // Rebuilds the welcome screen's connection line (the model and directory
    // are links); also called on resizes, since the table follows the area width.
    void updateConnectionLabel();
    // Removes the welcome screen and clears the member references (deleteLater()
    // is asynchronous); restores the top alignment. Call before adding a message.
    void removePropsWidget();
    // Creates the welcome screen and shows it centred in the message area
    // (the layout is aligned to the centre while it is the only item).
    void showWelcomeScreen();
    // The display name of the active model (router id, the loaded model's
    // file name in single-model mode, or "Human Editor").
    QString selectedModelDisplayName() const;
    // Shows the model details dialog (the llama.cpp web-UI model info: path,
    // type, context, modalities, tokens, build, and the Jinja chat template
    // with syntax highlighting).
    void showModelDetails();
    // Opens a folder picker to change the working directory the tools run in.
    void changeWorkingDirectory();
    // Context menu of the welcome screen's working-directory link: reset the
    // directory to the startup project's or the default projects directory.
    void showWorkingDirectoryResetMenu(const QPoint &globalPos);
    // Toggles the in-place edit button on all assistant message widgets
    // after the "Human Editor" endpoint was (de)selected.
    void applyHumanEditorMode();
    // Opens a "Human Editor" document as a regular text editor in a new
    // split next to the chat.  \a msgId > 0: in-place edit of that stored
    // message; otherwise a new pending reply for \a convId.
    void openHumanEditorDocument(const QString &convId, qint64 msgId, const QString &text);
    bool eventFilter(QObject *obj, QEvent *event) override;

private:
    TextEditor::TextDocumentPtr m_document;
    AutoScrollArea *m_scrollArea{nullptr};
    QWidget *m_messageContainer{nullptr};
    ChatInput *m_input{nullptr};
    QVBoxLayout *m_messageLayout{nullptr};
    QVector<ChatMessage *> m_messageWidgets; // keep for cleanup
    std::optional<Message> m_editedMessage;
    QWidget *m_propsWidget{nullptr};
    QLabel *m_connectionLabel{nullptr}; // "You are connected to ..." line in m_propsWidget
    bool m_workdirLinkHovered{false}; // the welcome screen's dir link is under the cursor
    QWidget *m_followUpWidget{nullptr};
    QPointer<QWidget> m_statusBar; // returned by toolBar(); owned by this editor
    QLabel *m_speedLabel{nullptr};
    QLabel *m_timeLabel{nullptr};
    QLabel *m_contextLabel{nullptr};
    QToolButton *m_thinkingButton{nullptr};
    QMenu *m_thinkingMenu{nullptr};
    QActionGroup *m_thinkingActions{nullptr};
    QToolButton *m_steeringButton{nullptr};
    QMenu *m_steeringMenu{nullptr};
    QToolButton *m_followUpButton{nullptr};
    QToolButton *m_titleButton{nullptr};
    QComboBox *m_modelCombo{nullptr};
    // "Downloading... NN%" / "Loading model..." feedback next to the model
    // combo while the selected model loads (the router may fetch files first).
    QLabel *m_modelProgressLabel{nullptr};
    QString m_progressModelId; // the selected model the samples belong to
    qint64 m_lastDownloadProgressMs{-1}; // monotonic ms of the last progress event, -1: none
    qint64 m_lastDoneBytes{0};
    qint64 m_lastTotalBytes{0};
    int m_lastDonePercent{-1}; // -1 when the total is unknown
    // Last load-stage progress sample (see ChatManager::modelLoadProgress).
    QStringList m_lastLoadStages;
    QString m_lastLoadStage;
    double m_lastLoadValue{0.0};
    qint64 m_lastLoadProgressMs{-1};
    QElapsedTimer m_progressClock;
    qint64 m_progressShownMs{-1}; // when the label became visible, -1: never
    // Re-checks the freshness windows while the label is visible, so a stalled
    // feed cannot leave a stale percentage on screen.
    QTimer *m_progressRefreshTimer{nullptr};

    // Core::IFindSupport backing the standard in-chat "Find" bar.  It is
    // aggregated with the editor widget so the FindToolBar of the current
    // document can locate it (and the FindToolBarPlaceHolder it docks into).
    ChatEditorFindSupport *m_findSupport{nullptr};
    // The placeholder the Find bar docks into; its visibility tells whether
    // the bar is currently shown in this editor (Escape closes it, see
    // eventFilter()).
    Core::FindToolBarPlaceHolder *m_findPlaceHolder{nullptr};
    QString m_viewingConvId;

    // All live chat editors; used so a font-zoom change can re-render every
    // visible conversation and so the zoom commands can tell whether the
    // active editor is a chat.
    static QSet<ChatEditor *> s_instances;
    // Coalesces rapid Ctrl+mouse-wheel notches into a single re-render.
    QTimer *m_zoomDebounceTimer{nullptr};
};

void setupChatEditor();
} // namespace LlamaCpp
