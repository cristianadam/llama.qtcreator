#pragma once
#include "tool.h"

#include <QJsonObject>

namespace LlamaCpp::Tools {

/** Maintains the conversation's task list for multi-step work. Stateless:
 *  the model always sends the complete list, which replaces the previous
 *  one; it is rendered as a markdown checklist in the details view. */
class TodoWriteTool : public Tool
{
public:
    QString name() const override;
    QString streamingSummary(const QString &partialArguments) const override;
    QString toolDefinition() const override;
    QString oneLineSummary(const QJsonObject &args) const override;
    QString summaryPreview(const QJsonObject &args,
                           const QString &result,
                           bool ok) const override;
    QString detailsMarkdown(const QJsonObject &args,
                            const QString &result,
                            bool ok) const override;
    void run(const QJsonObject &arguments,
             std::function<void(const QString &output, bool ok)> done) const override;
};

} // namespace LlamaCpp::Tools
