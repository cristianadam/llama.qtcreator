#include "hostmemory.h"

#include <QFile>
#include <QProcess>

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

// The `--list-devices` probe's patience: a hung or missing binary must not
// stall the caller.
constexpr int kDeviceProbeTimeoutMs = 3000;

// One `--list-devices` invocation; both streams (some builds print
// diagnostics to stderr).
QByteArray runListDevices(const QString &binaryPath, const QStringList &args)
{
    QProcess process;
    process.start(binaryPath, args);
    if (!process.waitForStarted(kDeviceProbeTimeoutMs))
        return {};
    if (!process.waitForFinished(kDeviceProbeTimeoutMs)) {
        process.kill();
        process.waitForFinished(kDeviceProbeTimeoutMs);
        return {};
    }
    return process.readAllStandardOutput() + process.readAllStandardError();
}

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
    const int colon = line.indexOf(':');
    if (colon < 0)
        return 0;
    bool ok = false;
    const qint64 kilobytes = line.mid(colon + 1).trimmed().split(' ').first().toLongLong(&ok);
    return ok ? kilobytes * 1024 : 0;
#endif
}

} // namespace

qint64 totalPhysicalMemoryBytes()
{
    static const qint64 total = totalPhysicalMemoryBytesUncached();
    return total;
}

bool parseListDevicesOutput(const QByteArray &output, QList<ComputeDevice> &devices)
{
    devices.clear();
    const QString text = QString::fromLocal8Bit(output);
    const int header = text.indexOf(QLatin1String("Available devices:"));
    if (header < 0)
        return false;
    // "  NVIDIA GeForce RTX 4060 Ti: NVIDIA GeForce RTX 4060 Ti (15944 MiB, 14143 MiB free)"
    const QStringList lines = text.mid(header).split(QLatin1Char('\n'));
    for (int i = 1; i < lines.size(); ++i) {
        const QString line = lines.at(i).trimmed();
        if (line.isEmpty())
            continue;
        if (line.startsWith(QLatin1String("(none)")))
            break; // a successful probe on a CPU-only machine
        // Anchor on the LAST parenthesis pair: the device name may contain
        // its own ("AMD Radeon(TM) 8060S Graphics (114326 MiB, ... free)").
        const int close = line.lastIndexOf(QLatin1Char(')'));
        const int open = line.lastIndexOf(QLatin1Char('('), close);
        if (open < 0 || close < 0)
            continue; // not a device line
        const QString inner = line.mid(open + 1, close - open - 1); // "15944 MiB, 14143 MiB free"
        const int comma = inner.indexOf(QLatin1Char(','));
        if (comma < 0)
            continue;
        bool okTotal = false;
        bool okFree = false;
        const qint64 totalMib
                = inner.left(comma).trimmed().split(QLatin1Char(' ')).first().toLongLong(&okTotal);
        const qint64 freeMib = inner.mid(comma + 1).trimmed()
                                        .split(QLatin1Char(' ')).first().toLongLong(&okFree);
        if (!okTotal || !okFree)
            continue;
        devices.append(ComputeDevice {totalMib * 1024 * 1024, freeMib * 1024 * 1024});
    }
    return true;
}

QList<ComputeDevice> computeDevicesForLlamaBinary(const QString &llamaBinaryPath)
{
#if defined(Q_OS_MACOS)
    // Metal shares system memory; the RAM budget already covers it.
    Q_UNUSED(llamaBinaryPath)
    return {};
#else
    // Cached per binary path (the Server page asks per model row); failures
    // are cached too - a path change re-probes.
    static QString cachedPath;
    static QList<ComputeDevice> cachedDevices;
    if (llamaBinaryPath.isEmpty())
        return {};
    if (cachedPath == llamaBinaryPath)
        return cachedDevices;
    cachedDevices.clear();
    cachedPath = llamaBinaryPath;
    // The app-managed launcher wraps the CLI under a `cli` subcommand: accept
    // whichever form prints the device section.
    const QList<QStringList> candidates = {
        {QStringLiteral("--list-devices")},
        {QStringLiteral("cli"), QStringLiteral("--list-devices")},
    };
    for (const QStringList &args : candidates) {
        QList<ComputeDevice> devices;
        if (parseListDevicesOutput(runListDevices(llamaBinaryPath, args), devices)) {
            cachedDevices = devices;
            break;
        }
    }
    return cachedDevices;
#endif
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

qint64 budgetFromDeviceAndMemory(qint64 totalRamBytes, qint64 freeDeviceMemoryBytes)
{
    const qint64 ramBudget = budgetFromTotalMemoryBytes(totalRamBytes);
    if (freeDeviceMemoryBytes <= 0)
        return ramBudget;
    // Unified memory reports the shared pool as device memory: the larger
    // avoids double-counting; a dGPU's VRAM stays below the RAM budget.
    return qMax(ramBudget, freeDeviceMemoryBytes);
}

qint64 hostMemoryBudgetBytes(const QString &llamaBinaryPath)
{
    qint64 freeDeviceBytes = 0;
    for (const ComputeDevice &device : computeDevicesForLlamaBinary(llamaBinaryPath))
        freeDeviceBytes += device.freeBytes;
    return budgetFromDeviceAndMemory(totalPhysicalMemoryBytes(), freeDeviceBytes);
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

