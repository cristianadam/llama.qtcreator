#pragma once

#include "tool.h"

namespace LlamaCpp::Tools {

/** Delegates a self-contained subtask to a sub-agent in a separate
 *  conversation; its final report is returned as the tool result. Sub-agent
 *  types: "explore" (read-only tools) and "general" (all except "task"/"ask_user"). */
class TaskTool : public LlamaCpp::Tool
{
public:
    QString name() const override;
    QString streamingSummary(const QString &partialArguments) const override;
    QString toolDefinition() const override;
    QString oneLineSummary(const QJsonObject &arguments) const override;
    QString detailsMarkdown(const QJsonObject &arguments,
                                    const QString &result,
                                    bool ok) const override;

    void run(const QJsonObject &arguments,
             std::function<void(const QString &output, bool ok)> done) const override;
    void abort() override;

private:
    //! The sub-conversation of the currently running task (empty when
    //! idle), so abort() can stop it.
    mutable QString m_convId;
};

//! The system prompt for the given subagent type ("explore" or "general").
QString taskSystemPromptFor(const QString &subagentType);

//! The whitelist of tools the given subagent type may use, filtered against
//! \a availableTools.  "explore" is restricted to the read-only tools,
//! "general" gets everything except "task" and "ask_user".
QStringList taskToolsFor(const QString &subagentType, const QStringList &availableTools);

//! Strips a leading thinking section (think-token block) from a stored
//! assistant message so that only the final report remains.
QString taskFinalReport(const QString &content);

} // namespace LlamaCpp::Tools
