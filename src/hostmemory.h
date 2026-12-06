#pragma once

#include <QtGlobal>  // qint64

namespace LlamaCpp {

// How well a model's estimated memory footprint matches this machine's budget.
enum class FitLevel
{
    Unknown,  // The size or the budget is unknown: do not judge.
    Fits,     // Comfortably within the budget.
    MightFit, // Over the budget but within the optimistic range (partial offload may carry it).
    NoWay,    // Far over the budget: it will likely fail to load or thrash.
};

// The total physical memory (bytes); 0 when it cannot be determined.
qint64 totalPhysicalMemoryBytes();

// The device-memory budget for model weights (bytes): min(0.75*RAM - 1 GiB
// slack, RAM - 4 GiB OS floor), the macOS app's formula; no VRAM probing.
qint64 hostMemoryBudgetBytes();

// Pure helpers (unit-tested):

// The budget for a given total memory (the formula above; 0 for an unknown total).
qint64 budgetFromTotalMemoryBytes(qint64 totalBytes);

// The estimated in-memory weight of a model file (file size x 1.05, the
// macOS app's weightOverheadMultiplier).
qint64 estimatedWeightBytes(qint64 fileBytes);

// The fit level of a weight estimate against a budget.
FitLevel classifyFit(qint64 weightBytes, qint64 budgetBytes);

// Convenience: classify a model file size against a budget
// (FitLevel::Unknown when either side is unknown).
FitLevel fitLevelForFileBytes(qint64 fileBytes, qint64 budgetBytes);

// Convenience: classify a model file size against this machine.
FitLevel modelFitLevel(qint64 fileBytes);

} // namespace LlamaCpp

