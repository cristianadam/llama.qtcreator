#pragma once
#include "tool.h"

#include <QJsonObject>
#include <QPair>
#include <QString>
#include <QVector>

namespace LlamaCpp::Tools {

class EditFileTool : public Tool
{
public:
    QString name() const override;
    QString toolDefinition() const override;
    QString oneLineSummary(const QJsonObject &args) const override;
    QString streamingSummary(const QString &partialArguments) const override;
    QString detailsMarkdown(const QJsonObject &args,
                                    const QString &result,
                                    bool ok) const override;
    QString summaryPreview(const QJsonObject &args, const QString &result, bool ok) const override;
    QVector<SourceLocation> sourceLocations(const QJsonObject &args,
                                            const QString &result,
                                            bool ok) const override;
    void run(const QJsonObject &arguments,
             std::function<void(const QString &output, bool ok)> done) const override;
};

//! Applies text replacements to \a content, writing the result to \a newContentOut.
//! Old text is matched against the original content (not incrementally), exact first
//! then fuzzy line-based (trailing whitespace, unicode); unique match unless \a replaceAll.
QString applyTextEdits(const QString &content,
                       const QVector<QPair<QString, QString>> &edits,
                       bool replaceAll,
                       QString &newContentOut,
                       int *replacementsOut = nullptr);

} // namespace LlamaCpp::Tools
