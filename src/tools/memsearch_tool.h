#pragma once
#include "tool.h"

#include "memindex.h"

namespace LlamaCpp::Tools {

class MemSearchTool : public Tool
{
public:
    QString name() const override;
    QString toolDefinition() const override;
    QString oneLineSummary(const QJsonObject &args) const override;
    //! Renders the search hits as the tool result text (also used by the tests).
    static QString formatResults(const QString &query, const QVector<MemoryHit> &hits);
    void run(const QJsonObject &arguments,
             std::function<void(const QString &output, bool ok)> done) const override;
};

} // namespace LlamaCpp::Tools
