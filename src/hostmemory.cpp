#include "hostmemory.h"

#include <QFile>

#if defined(Q_OS_MACOS)
#include <sys/sysctl.h>
#elif defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace LlamaCpp {

namespace {

// The macOS app's constants (Model+Compatibility.swift).
constexpr qint64 kOsFloorBytes = qint64(4) * 1024 * 1024 * 1024;
constexpr qint64 kFitSlackBytes = qint64(1) * 1024 * 1024 * 1024;
// The working-set approximation: the Metal recommendedMaxWorkingSetSize is
// ~75% of the RAM, and the macOS app falls back to physicalMem * 0.75.
constexpr int kWorkingSetPercent = 75;

// The Windows app's verdict tiers (HardwareFitHeuristic.cs).
constexpr double kComfortFactor = 0.9;
constexpr double kOptimismFactor = 1.25;

// The macOS app's weight overhead (fileSize * 1.05).
constexpr double kWeightOverheadMultiplier = 1.05;

qint64 totalPhysicalMemoryBytesUncached()
{
#if defined(Q_OS_MACOS)
    uint64_t bytes = 0;
    size_t length = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &length, nullptr, 0) == 0)
        return qint64(bytes);
    return 0;
#elif defined(Q_OS_WIN)
    MEMORYSTATUSEX status {};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status))
        return qint64(status.ullTotalPhys);
    return 0;
#else
    // Linux: the MemTotal line of /proc/meminfo (kB).
    QFile memInfo(QStringLiteral("/proc/meminfo"));
    if (!memInfo.open(QIODevice::ReadOnly | QIODevice::Text))
        return 0;
    const QByteArray line = memInfo.readLine();
    // "MemTotal:       16314560 kB"
    const int colon = line.indexOf(QLatin1Char(':'));
    if (colon < 0)
        return 0;
    bool ok = false;
    const qint64 kilobytes = line.mid(colon + 1).trimmed().split(QLatin1Char(' ')).first().toLongLong(&ok);
    return ok ? kilobytes * 1024 : 0;
#endif
}

} // namespace

qint64 totalPhysicalMemoryBytes()
{
    static const qint64 total = totalPhysicalMemoryBytesUncached();
    return total;
}

qint64 budgetFromTotalMemoryBytes(qint64 totalBytes)
{
    if (totalBytes <= 0)
        return 0;
    const qint64 workingSetBytes = totalBytes * kWorkingSetPercent / 100;
    const qint64 gpuLimbBytes = workingSetBytes - kFitSlackBytes;
    const qint64 ramLimbBytes = totalBytes - kOsFloorBytes;
    return qMax(qMin(gpuLimbBytes, ramLimbBytes), qint64(0));
}

qint64 hostMemoryBudgetBytes()
{
    return budgetFromTotalMemoryBytes(totalPhysicalMemoryBytes());
}

qint64 estimatedWeightBytes(qint64 fileBytes)
{
    if (fileBytes <= 0)
        return 0;
    return qint64(double(fileBytes) * kWeightOverheadMultiplier);
}

FitLevel classifyFit(qint64 weightBytes, qint64 budgetBytes)
{
    if (weightBytes <= 0 || budgetBytes <= 0)
        return FitLevel::Unknown;
    const double budget = double(budgetBytes);
    if (weightBytes <= budget * kComfortFactor)
        return FitLevel::Fits;
    if (weightBytes <= budget * kOptimismFactor)
        return FitLevel::MightFit;
    return FitLevel::NoWay;
}

FitLevel fitLevelForFileBytes(qint64 fileBytes, qint64 budgetBytes)
{
    return classifyFit(estimatedWeightBytes(fileBytes), budgetBytes);
}

FitLevel modelFitLevel(qint64 fileBytes)
{
    return fitLevelForFileBytes(fileBytes, hostMemoryBudgetBytes());
}

} // namespace LlamaCpp

