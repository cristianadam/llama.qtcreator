#pragma once

#include <QByteArray>
#include <QDebug>
#include <QList>
#include <QString>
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

// A compute device reported by the llama binary's `--list-devices` probe.
struct ComputeDevice
{
    qint64 totalBytes = 0;
    qint64 freeBytes = 0;
};

inline bool operator==(const ComputeDevice &a, const ComputeDevice &b)
{
    return a.totalBytes == b.totalBytes && a.freeBytes == b.freeBytes;
}

inline QDebug operator<<(QDebug dbg, const ComputeDevice &device)
{
    QDebugStateSaver saver(dbg);
    dbg.nospace() << "ComputeDevice(total=" << device.totalBytes
                  << ", free=" << device.freeBytes << ')';
    return dbg;
}

// The compute devices of the llama binary (synchronous probe, cached per
// binary path; empty on failure or no accelerators; macOS is not probed).
QList<ComputeDevice> computeDevicesForLlamaBinary(const QString &llamaBinaryPath);

// Pure: parse the `--list-devices` output; false when it has no device
// section, true with an empty list for "(none)" (CPU-only).
bool parseListDevicesOutput(const QByteArray &output, QList<ComputeDevice> &devices);

// The device-memory budget for model weights (bytes): the RAM formula
// (min(0.75*RAM - 1 GiB, RAM - 4 GiB)) plus free device memory on
// Linux/Windows (see budgetFromDeviceAndMemory()).
qint64 hostMemoryBudgetBytes(const QString &llamaBinaryPath = QString());

// Pure: the budget for a given total memory (the formula above; 0 for an
// unknown total).
qint64 budgetFromTotalMemoryBytes(qint64 totalBytes);

// Pure: the larger of the RAM budget and the summed free device memory
// (0 = no device info) - never the sum, which would double-count unified
// memory (Strix Halo); a dGPU's VRAM stays below the RAM budget.
qint64 budgetFromDeviceAndMemory(qint64 totalRamBytes, qint64 freeDeviceMemoryBytes);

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

