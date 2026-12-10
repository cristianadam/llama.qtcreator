#pragma once

#include <QJsonValue>
#include <QJsonObject>
#include <QString>
#include <QVariantMap>

#include <QList>
#include <QVector>
#include <functional>

#include <utils/filepath.h>

namespace LlamaCpp {

//! A tool call from a "tool_calls" extra (id, function name, raw argument
//! JSON).
struct ToolCallInfo
{
    QString id;
    QString name;
    QString argumentsJson;
};

//! A file position a tool call points into: the changed line of a file it
//! created or edited. The chat's context menu offers "Go to source location".
struct SourceLocation
{
    Utils::FilePath file;
    int line = 1; // 1-based
};

class Tool
{
public:
    virtual ~Tool() = default;

    //! The conversation this tool call belongs to; set by the chat manager
    //! before run() and empty when the tool runs outside a conversation.
    QString conversationId() const { return m_conversationId; }
    void setConversationId(const QString &id) { m_conversationId = id; }

    /*! Returns the name that appears in the JSON schema, e.g. "bash",
        "apply_patch", ... */
    virtual QString name() const = 0;

    /*! Returns a short summary derived from the (possibly incomplete) raw
        argument JSON being streamed; empty when nothing meaningful yet. */
    virtual QString streamingSummary(const QString &partialArguments) const { return {}; }

    /*! Returns the JSON tool defintion */
    virtual QString toolDefinition() const = 0;

    /*! Human-readable one-liner that will be shown as the <summary>
        of the <details> block, e.g.   "> running python"
        or "> create file src/main.cpp". */
    virtual QString oneLineSummary(const QJsonObject &arguments) const = 0;

    /*! Full markdown placed inside the <details> block; \a ok says whether
        the run succeeded. Override for a custom view (diff, code, table). */
    virtual QString detailsMarkdown(const QJsonObject &arguments,
                                    const QString &result,
                                    bool ok) const;

    /*! Short markdown preview shown in the collapsed summary, limited to toolPreviewLineCount() lines. */
    /*! The default derives it from detailsMarkdown() and is empty on failure; empty shows nothing. */
    virtual QString summaryPreview(const QJsonObject &arguments,
                                   const QString &result,
                                   bool ok) const;

    /*! The file positions this call points into (changed lines of files it
        created or edited); the chat's context menu offers "Go to source
        location". Empty when the call has not succeeded or touches no file. */
    virtual QVector<SourceLocation> sourceLocations(const QJsonObject &arguments,
                                                    const QString &result,
                                                    bool ok) const
    {
        Q_UNUSED(arguments);
        Q_UNUSED(result);
        Q_UNUSED(ok);
        return {};
    }

    /*! Executes the tool. done is called exactly once when the tool
        finishes, with the textual output and a success flag. */
    virtual void run(const QJsonObject &arguments,
                     std::function<void(const QString &output, bool ok)> done) const
        = 0;

    //! @p onOutput receives the tail of the output produced so far while
    //! the tool runs (throttling is the caller's job).
    using OutputHandler = std::function<void(const QString &partialOutput)>;

    /*! Whether runLive() reports live output while the tool runs. */
    virtual bool supportsLiveOutput() const { return false; }

    /*! Like run(), but additionally reports the output tail while the
        tool runs.  The default implementation ignores the live channel; */
    virtual void runLive(const QJsonObject &arguments,
                         const OutputHandler &onOutput,
                         std::function<void(const QString &output, bool ok)> done) const
    {
        Q_UNUSED(onOutput);
        run(arguments, done);
    }

    /*! Aborts an in-flight execution (user pressed Escape); done must eventually be
        called with ok=false. Safe to call any number of times, even before or after run(). */
    virtual void abort() {}

private:
    QString m_conversationId;
};

//! Wraps \a content in a markdown code fence (optionally with an \a info string).
//! The fence has one extra backtick so content with triple backticks cannot close it.
QString codeFence(const QString &content, const QString &info = {});

//! Wraps \a text in a markdown inline code span. Text that itself contains a
//! backtick is wrapped in space-padded double backticks, which CommonMark strips.
QString codeSpan(const QString &text);

//! Truncates \a text for inline display to \a maxLines lines and
//! previewCharLimit(\a maxLines) characters; an open code fence is closed.
QString truncatedPreview(const QString &text, int maxLines);

//! The number of lines shown in a collapsed tool-call preview (the "Tool
//! preview lines" setting, clamped to at least 1).  Every tool uses the
//! same count, so the previews are comparable across tools.
int toolPreviewLineCount();

//! Character budget of a \a maxLines-line preview: 120 characters per line,
//! the width of a modern terminal.
int previewCharLimit(int maxLines);

//! Collapsed-view preview for plain line-list results (find, ls, search): the
//! first toolPreviewLineCount() lines in a code fence; empty on failure.
QString listPreview(const QString &result, bool ok);

//! Wraps \a text and an image \a dataUrl into one result string that
//! ChatManager stores/sends as content parts (text + image_url) for vision models.
QString toolResultWithImage(const QString &text, const QString &dataUrl);

//! Splits a string created by toolResultWithImage() back into \a text and
//! \a dataUrl.  Returns false, leaving both untouched, when \a output
//! carries no image.
bool splitToolResultImage(const QString &output, QString &text, QString &dataUrl);

//! Display text of a tool-result "content" value that is either a plain
//! string or an array of content parts (text + image_url); image parts are
//! skipped.
QString toolResultText(const QJsonValue &content);

//! The call a "tool" message displays: the one its "tool_result" refers
//! to, or the first call while the result is still pending.  Empty when
//! the message has no tool call.
ToolCallInfo toolCallInfoForMessage(const QList<QVariantMap> &extra);

} // namespace LlamaCpp
