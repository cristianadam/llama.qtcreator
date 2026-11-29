#include "bash_tool.h"
#include "factory.h"
#include "llamasettings.h"
#include "llamatr.h"
#include "linux_sandbox.h"
#include "niubash.h"
#include "tool_utils.h"
#include "windows_sandbox.h"

#include <QtTaskTree/qprocesstask.h>
#include <QtTaskTree/qtasktree.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLoggingCategory>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QUuid>

#include <projectexplorer/kit.h>
#include <projectexplorer/project.h>
#include <projectexplorer/projectmanager.h>
#include <utils/environment.h>
#include <utils/filepath.h>
#include <utils/temporaryfile.h>

#if defined(Q_OS_UNIX)
#include <signal.h>
#include <unistd.h>
#endif

using namespace ProjectExplorer;
using namespace Utils;
using namespace QtTaskTree;

namespace LlamaCpp::Tools {

Q_LOGGING_CATEGORY(bashToolLog, "llama.cpp.chat.bash", QtWarningMsg)

constexpr int kDefaultTimeoutMs = 120 * 1000;
constexpr int kMaxTimeoutMs = 10 * 60 * 1000;
constexpr int kMaxOutputLines = 2000;
constexpr int kMaxOutputBytes = 50 * 1024; // 50 KB

namespace {

struct BashSpec
{
    QString program;
    QString executeFlag;
    QString error; // non-empty when no usable bash was found
};

struct SandboxSpec
{
    QString program; // sandbox wrapper executable
    QStringList arguments; // wrapper arguments, the command follows them
    QString error; // non-empty when the sandbox is requested but unavailable
    bool commandIncluded = false; // the arguments already carry the command
    // (the MXC config embeds the command line) - nothing is appended
};

} // namespace

/*! Locates the bash shipped with Git for Windows, mirroring how the
    terminal plugin finds it: next to the git executable, then in the
    default Program Files installation directories. */
Utils::FilePath findGitBash()
{
#if defined(Q_OS_WIN)
    const FilePath git = FilePath::fromUserInput(QStandardPaths::findExecutable("git.exe"));
    if (git.exists()) {
        const FilePath gitBash = git.parentDir().parentDir().pathAppended(QStringLiteral("bin/bash.exe"));
        if (gitBash.exists())
            return gitBash;
    }
    const QStringList programFiles = {qEnvironmentVariable("ProgramFiles"),
                                      qEnvironmentVariable("ProgramFiles(x86)")};
    for (const QString &dir : programFiles) {
        if (dir.isEmpty())
            continue;
        const FilePath gitBash =
            FilePath::fromString(dir + QStringLiteral("/Git/bin/bash.exe"));
        if (gitBash.exists())
            return gitBash;
    }
#endif
    return {};
}

Utils::FilePath defaultGitBash()
{
#if defined(Q_OS_WIN)
    const FilePath onPath =
        FilePath::fromUserInput(QStandardPaths::findExecutable("bash.exe"));
    if (onPath.exists()
        && windowsShellInstallRoot(onPath.toUserOutput()).error.isEmpty())
        return onPath;
    return findGitBash();
#else
    const FilePath binBash = FilePath::fromString(QStringLiteral("/bin/bash"));
    if (binBash.exists())
        return binBash;
    const FilePath onPath =
        FilePath::fromUserInput(QStandardPaths::findExecutable("bash"));
    if (onPath.exists())
        return onPath;
    return FilePath::fromString(QStringLiteral("/bin/sh"));
#endif
}

namespace {

// The bash the tool uses when the "bash" setting is empty: the default bash
// for the platform (resolved here rather than in the settings, so the
// settings widget only knows that an empty field means "the default bash").
FilePath defaultBashPath()
{
#if defined(Q_OS_WIN)
    return defaultGitBash();
#else
    const FilePath binBash = FilePath::fromString(QStringLiteral("/bin/bash"));
    if (binBash.exists())
        return binBash;
    const FilePath onPath =
        FilePath::fromUserInput(QStandardPaths::findExecutable("bash"));
    if (onPath.exists())
        return onPath;
    return FilePath::fromString(QStringLiteral("/bin/sh"));
#endif
}

// The bash the tool uses: the Tools settings "bash:" field, then the platform
// default. Never $SHELL/cmd.exe; on Windows only a recognized install (not WSL).
BashSpec bashSpec()
{
    const FilePath configured = settings().bashPath();
    if (!configured.isEmpty() && configured.exists())
        return { configured.toUserOutput(), QStringLiteral("-c"), {} };
    const FilePath fallback = defaultBashPath();
    if (!fallback.isEmpty())
        return { fallback.toUserOutput(), QStringLiteral("-c"), {} };
    return { {}, {},
             Tr::tr("No bash shell found. Install Git for Windows "
                    "(https://git-scm.com/download/win) or add a bash to PATH, "
                    "or download niubash from the Llama.cpp Chat tools "
                    "settings page.") };
}

#if defined(Q_OS_WIN)
// cmd.exe switch spelling: Git Bash (MSYS2) rewrites args and needs "cmd //c"
// (bare /c is read as a path); niubash passes args through and needs "cmd /c".
QString cmdSwitchSpelling(const BashSpec &spec)
{
    const FilePath program = FilePath::fromUserInput(spec.program);
    if (Niubash::downloadedPath().isFile() && program == Niubash::downloadedPath())
        return QStringLiteral("cmd /c");
    if (windowsShellInstallRoot(spec.program).error.isEmpty())
        return QStringLiteral("cmd //c");
    // A custom "bash:" override that is not the downloaded niubash: assume
    // the MSYS2 spelling, the one Git Bash and MSYS2 bashes need.
    return QStringLiteral("cmd //c");
}
#endif

// Escapes a path for use inside a double-quoted sandbox-exec profile string.
QString profileString(const QString &path)
{
    QString escaped = path;
    escaped.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    escaped.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return escaped;
}

#if defined(Q_OS_MACOS)

// Allow-all profile; deny writes outside the writable locations, credential reads, and network.
// Rule paths must be canonical (kernel quirk); the last matching rule wins, so order is load-bearing.
QString macSandboxProfile(const QString &cwd)
{
    const QString workDir = profileString(resolvedPath(cwd));
    const QString tmpDir = resolvedPath(QDir::tempPath());
    const QString envTmpDir = qEnvironmentVariable("TMPDIR");

    // Unreadable credential locations plus the user-configured deny-read
    // directories (skipped when the working directory is inside one of
    // them).
    QStringList readDenies;
    QStringList secretWriteDenies;
    for (const SecretReadPath &secret : denyReadPaths()) {
        const QString secretPath = resolvedPath(secret.path);
        if (secretPath.isEmpty())
            continue;
        secretWriteDenies << QStringLiteral("  (subpath \"") + profileString(secretPath)
                           + QStringLiteral("\")");
        if (!pathCovers(secretPath, resolvedPath(cwd)))
            readDenies << QStringLiteral("  (subpath \"") + profileString(secretPath)
                        + QStringLiteral("\")");
    }

    QStringList writable = {
        QStringLiteral("  (subpath \"") + workDir + QStringLiteral("\")"),
        QStringLiteral("  (subpath \"/private/tmp\")"),
        QStringLiteral("  (subpath \"/private/var/folders\")"),
    };
    if (!tmpDir.isEmpty())
        writable << QStringLiteral("  (subpath \"") + profileString(tmpDir) + QStringLiteral("\")");
    if (!envTmpDir.isEmpty() && !resolvedPath(envTmpDir).isEmpty())
        writable << QStringLiteral("  (subpath \"") + profileString(resolvedPath(envTmpDir))
                        + QStringLiteral("\")");
    // Extra writable directories from the Sandbox settings page.
    for (const QString &dir : sandboxWritableDirs()) {
        const QString resolved = resolvedPath(dir);
        if (!resolved.isEmpty())
            writable << QStringLiteral("  (subpath \"") + profileString(resolved)
                            + QStringLiteral("\")");
    }
    // The /dev nodes shell redirections and common tools write to. A
    // subpath allow of /dev would also open the block devices (dd, mkfs).
    writable << QStringLiteral("  (literal \"/dev/null\")")
             << QStringLiteral("  (literal \"/dev/zero\")")
             << QStringLiteral("  (literal \"/dev/random\")")
             << QStringLiteral("  (literal \"/dev/urandom\")")
             << QStringLiteral("  (literal \"/dev/tty\")")
             << QStringLiteral("  (literal \"/dev/dtracehelper\")")
             << QStringLiteral("  (subpath \"/dev/fd\")"); // process substitution

    QString profile = QStringLiteral("(version 1)\n"
                                     "(allow default)\n"
                                     "(deny file-write*)\n");
    profile += QStringLiteral("(allow file-write*\n") + writable.join(QLatin1Char('\n'))
             + QStringLiteral("\n)\n");
    // .qtcreator (the project settings) and, while its protection is on,
    // .git stay write-denied inside the writable ones; case-insensitive.
    QStringList protectedDenies = {
        QStringLiteral("  (regex #\"/\\.[Qq][Tt][Cc][Rr][Ee][Aa][Tt][Oo][Rr](/|$)\")"),
    };
    if (sandboxProtectsGitDirs())
        protectedDenies.prepend(QStringLiteral("  (regex #\"/\\.[Gg][Ii][Tt](/|$)\")"));
    profile += QStringLiteral("(deny file-write*\n") + protectedDenies.join(QLatin1Char('\n'))
             + QLatin1Char('\n');
    if (!secretWriteDenies.isEmpty())
        profile += secretWriteDenies.join(QLatin1Char('\n')) + QLatin1Char('\n');
    profile += QStringLiteral(")\n");
    // No network by default: network* is the only valid spelling (there are
    // no network-out/in symbols) and it covers Unix sockets. Settings can lift.
    if (!sandboxAllowsNetwork())
        profile += QStringLiteral("(deny network*)\n");
    if (!readDenies.isEmpty())
        profile += QStringLiteral("(deny file-read*\n") + readDenies.join(QLatin1Char('\n'))
                 + QStringLiteral("\n)\n");
    return profile;
}

#endif

// Builds the platform sandbox wrapper (bwrap/sandbox-exec/wxc-exec) confining
// the command to the working directory and temp; \a env is the command's env.
SandboxSpec sandboxSpec(const QString &cwd,
                        const QProcessEnvironment &env,
                        const BashSpec &shell, // the command line (Windows only)
                        const QString &command, // (the MXC configuration embeds it)
                        int timeoutMs) // the command timeout (Windows only)
{
#if defined(Q_OS_WIN)
    // The MXC configuration embeds the full command line, so the wrapper
    // arguments are complete: the shell and the command do not follow.
    const QString commandLine
        = quoteWindowsArgument(shell.program) + QLatin1Char(' ')
        + shell.executeFlag + QLatin1Char(' ')
        + quoteWindowsArgument(command);
    const WindowsSandboxSpec windows
        = windowsSandboxSpec(cwd, env, commandLine, timeoutMs, shell.program);
    return { windows.program, windows.arguments, windows.error, true };
#elif defined(Q_OS_MACOS)
    const FilePath exe =
        FilePath::fromUserInput(QStandardPaths::findExecutable("sandbox-exec"));
    if (!exe.exists())
        return { {}, {}, Tr::tr("The sandbox-exec executable was not found; "
                                "sandboxing is unavailable on this system.") };
    return { exe.toUserOutput(),
             { QStringLiteral("-p"), macSandboxProfile(cwd) },
             {} };
#else
    const LinuxSandboxSpec linux = linuxSandboxSpec(cwd);
    return { linux.program, linux.arguments, linux.error };
#endif
}

QProcessEnvironment shellEnvironment()
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    if (const Project *p = ProjectManager::startupProject()) {
        if (const Kit *kit = p->activeKit())
            env = kit->buildEnvironment().toProcessEnvironment();
    }
    // The captured output is not a TTY, so force color output (CLICOLOR_FORCE,
    // FORCE_COLOR, TERM) to keep the colors a real terminal would show.
    env.insert(QStringLiteral("CLICOLOR_FORCE"), QStringLiteral("1"));
    env.insert(QStringLiteral("FORCE_COLOR"), QStringLiteral("1"));
    env.insert(QStringLiteral("TERM"), QStringLiteral("xterm-256color"));
    return env;
}

/*! Locates Qt Creator's process stub (reliable kill, crash reporting via the
    control socket). Empty string when unavailable (plain shell fallback). */
QString findProcessStub()
{
    QString exe = QStringLiteral("qtcreator_process_stub");
#if defined(Q_OS_WIN)
    exe += QStringLiteral(".exe");
#endif
    const QString overridePath = qEnvironmentVariable("LLAMA_SHELL_STUB");
    const FilePath stub = overridePath.isEmpty()
            ? FilePath::fromUserInput(QCoreApplication::applicationDirPath())
                      .pathAppended(QLatin1String(RELATIVE_LIBEXEC_PATH))
                      .pathAppended(exe)
            : FilePath::fromUserInput(overridePath);
    return stub.exists() ? stub.toFSPathString() : QString();
}

/*! Writes the environment as a NUL separated "KEY=VALUE" list file, the
    format the process stub reads with its -e option. Returns an empty
    string on failure. */
QString writeEnvironmentFile(const QProcessEnvironment &env, QObject *parent)
{
    QTemporaryFile *file = new QTemporaryFile(parent);
    if (!file->open()) {
        delete file;
        return {};
    }
    for (const QString &key : env.keys())
        file->write((key + QLatin1Char('=') + env.value(key) + QLatin1Char('\0')).toUtf8());
    file->flush();
    return file->fileName();
}

/*! Kills \a process's whole group (it leads its own session) so background
    jobs do not outlive a timeout or abort. No-op on Windows (no job object). */
void killProcessGroup(const QProcess *process)
{
#if defined(Q_OS_UNIX)
    if (!process || process->state() == QProcess::NotRunning)
        return;
    const qint64 pid = process->processId();
    if (pid > 0)
        ::kill(-static_cast<pid_t>(pid), SIGKILL);
#else
    Q_UNUSED(process)
#endif
}

/*! Saves \a text to a uniquely named temporary file so that truncated output
    can be recovered. Returns an empty string when saving fails. */
QString saveFullOutput(const QString &text)
{
    const QString path
        = QDir::tempPath() + QStringLiteral("/llama-bash-")
          + QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".log");
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.write(text.toUtf8());
    file.close();
    return path;
}

struct TruncatedOutput
{
    QString content;
    QString note; // empty unless the output was truncated
};

/*! Keeps only the tail of \a text, bounded by kMaxOutputLines lines and
    kMaxOutputBytes (whichever limit is hit first). The full output of
    truncated results is saved to a temporary file and referenced in \c note. */
TruncatedOutput truncateOutput(const QString &text)
{
    TruncatedOutput result{text, {}};
    if (text.isEmpty())
        return result;

    const int totalLines
        = text.count(QLatin1Char('\n')) + (text.endsWith(QLatin1Char('\n')) ? 0 : 1);
    QString keep = text;
    bool truncatedByLines = false;

    if (totalLines > kMaxOutputLines) {
        int from = 0;
        int found = 0;
        const int target = totalLines - kMaxOutputLines;
        for (int pos = keep.indexOf('\n'); pos != -1 && found < target;
             pos = keep.indexOf('\n', pos + 1)) {
            from = pos + 1;
            ++found;
        }
        keep = keep.mid(from);
        truncatedByLines = true;
    }

    QByteArray utf8 = keep.toUtf8();
    bool truncatedByBytes = false;
    if (utf8.size() > kMaxOutputBytes) {
        int pos = utf8.size() - kMaxOutputBytes;
        const int nl = utf8.indexOf('\n', pos);
        if (nl != -1)
            pos = nl + 1;
        keep = QString::fromUtf8(utf8.mid(pos));
        truncatedByBytes = true;
    }

    if (!truncatedByLines && !truncatedByBytes)
        return result;

    result.content = keep;
    QString note = Tr::tr("[Output truncated: %1]")
                       .arg(truncatedByLines
                                ? Tr::tr("showing last %1 of %2 lines")
                                      .arg(kMaxOutputLines)
                                      .arg(totalLines)
                                : Tr::tr("showing last %1 KB").arg(kMaxOutputBytes / 1024));
    const QString fullPath = saveFullOutput(text);
    if (!fullPath.isEmpty())
        note += QStringLiteral(" ") + Tr::tr("Full output saved to: %1").arg(fullPath);
    result.note = note;
    return result;
}

} // namespace

// State shared between the task tree callbacks (all access is main-thread);
// owns the stub's control server and temp files, released on destruction.
class BashState : public QObject
{
public:
    explicit BashState() = default;

    QString stubPath;
    QString socketName;
    // Temp directory (0700) holding the stub control socket on non-Windows
    // systems; auto-removed when the state is destroyed.
    std::unique_ptr<Utils::TemporaryFilePath> socketDir;
    QString envFilePath;
    QLocalSocket *controlSocket = nullptr; // owned by the control server
    QProcess *process = nullptr; // owned by the task tree, set in onSetup

    bool usedStub = false;
    bool crashed = false;
    bool timedOut = false;
    bool aborted = false; // the user pressed Escape
    QProcess::ProcessError processError = QProcess::UnknownError;
    QString errorString;
    QProcess::ExitStatus exitStatus = QProcess::NormalExit;
    int exitCode = -1;
    QString output;
};

const bool registered = [] {
    ToolFactory::instance().registerCreator(BashTool{}.name(),
                                            []() { return std::make_unique<BashTool>(); });
    return true;
}();

QString BashTool::name() const
{
    return QStringLiteral("bash");
}

QString BashTool::toolDefinition() const
{
    QString description = QStringLiteral(
        "Executes a bash/POSIX command and returns combined stdout and stderr "
        "(Windows uses a native bash). Use for terminal operations (git, npm, "
        "docker, builds, tests); not for reading, writing, editing or searching "
        "files - use the dedicated tools. Output may contain ANSI color escapes; "
        "ignore them. Limited to the last 2000 lines or 50 KB; when truncated, the "
        "full output is saved to a temp file and its path is reported. Non-zero "
        "exit, crash, or timeout is a failure, including the output produced so far.");
#if defined(Q_OS_WIN)
    if (const BashSpec spec = bashSpec(); spec.error.isEmpty())
        description += QStringLiteral(
            " The bash runs on Windows. To run a Windows command, use "
            "%1 (the doubled slash is MSYS's escape for its argument "
            "rewriting; it is required with Git Bash and must be omitted "
            "with niubash, whose arguments pass through untouched).")
                .arg(cmdSwitchSpelling(spec));
#endif
    if (sandboxEnabled(ProjectManager::startupProject())) {
        QString note = QStringLiteral(
            " Commands run sandboxed: only the working directory, temp locations "
            "and the extra writable dirs (Sandbox settings) are writable (except "
            ".qtcreator");
        if (sandboxProtectsGitDirs())
            note += QStringLiteral(" .git is read-only (\"Protect .git "
                                   "directories\" is on);");
        note += QStringLiteral(" credential locations (~/.ssh, ~/.aws, "
                               "~/.gnupg, ~/.kube, ~/.netrc, ~/.git-credentials, "
                               "~/.config/gh, ...) are not readable, and "
                               "credential env vars are removed");
        if (!sandboxAllowsNetwork())
            note += QStringLiteral(
                ". No network access - use the webfetch and websearch tools");
        note += QStringLiteral(
            ". workdir must be inside a writable location; on Linux /tmp is "
            "fresh per command, on Windows the command runs in a container "
            "seeing only the granted locations.");
        description += note;
    }
    return QString::fromUtf8(R"raw(
    {
        "type": "function",
        "function": {
            "name": "bash",
            "description": "%1",
            "parameters": {
                "type": "object",
                "properties": {
                    "command": {
                        "type": "string"
                    },
                    "workdir": {
                        "type": "string",
                        "description": "Working directory (relative or absolute, defaults to the tools' working directory); use instead of 'cd'."
                    },
                    "timeout": {
                        "type": "integer",
                        "description": "Timeout in milliseconds (default 120000, max 600000)."
                    }
                },
                "required": ["command"],
                "strict": true
            }
        }
    })raw").arg(description);
}

QString BashTool::oneLineSummary(const QJsonObject &arguments) const
{
    const QString command = arguments.value("command").toString();
    // Only the first line goes into the summary; multi-line commands
    // (heredocs, etc.) are signalled with an ellipsis.
    QString firstLine = command.section(QLatin1Char('\n'), 0, 0).trimmed();
    if (command.contains(QLatin1Char('\n')))
        firstLine += QStringLiteral(" ...");
    if (firstLine.isEmpty())
        return {};
    return Tr::tr("running %1").arg(codeSpan(firstLine));
}

void BashTool::run(const QJsonObject &arguments,
                   std::function<void(const QString &, bool)> done) const
{
    runCommand(arguments, std::move(done), OutputHandler{});
}

void BashTool::runLive(const QJsonObject &arguments,
                       const OutputHandler &onOutput,
                       std::function<void(const QString &, bool)> done) const
{
    runCommand(arguments, std::move(done), onOutput); // copy - see runCommand()
}

void BashTool::abort()
{
    BashState *state = m_state;
    m_state = nullptr;
    if (!state)
        return;
    state->aborted = true;
    if (state->usedStub) {
        // Kill the inferior (shell) over the control socket; fall back to
        // killing the stub itself if the socket is not usable.
        if (state->controlSocket && state->controlSocket->isWritable()) {
            state->controlSocket->write("k", 1);
            state->controlSocket->flush();
        } else if (state->process && state->process->state() != QProcess::NotRunning) {
            state->process->kill();
        }
    } else if (state->process && state->process->state() != QProcess::NotRunning) {
        state->process->kill();
    }
    // Background jobs of the command would survive both kills.
    killProcessGroup(state->process);
}

void BashTool::runCommand(const QJsonObject &arguments,
                          std::function<void(const QString &, bool)> done,
                          OutputHandler onOutput) const
{
    const QString command = arguments.value("command").toString().trimmed();
    if (command.isEmpty()) {
        done(Tr::tr("Error: the command must not be empty."), false);
        return;
    }

    const bool sandboxed = sandboxEnabled(ProjectManager::startupProject());

    FilePath cwd = toolsWorkingDirectory();

    const QString workdir = arguments.value("workdir").toString();
    if (!workdir.isEmpty()) {
        const FilePath wd = FilePath::fromUserInput(workdir);
        // Cleaned, so ".." segments cannot walk out of the checked location.
        cwd = FilePath::fromString(
            cleanedPath((wd.isAbsolutePath() ? wd : cwd.pathAppended(workdir)).toFSPathString()));
    }

    const QString cwdString = cwd.toFSPathString();
    if (!QFileInfo::exists(cwdString) || !QFileInfo(cwdString).isDir()) {
        done(Tr::tr("Error: working directory does not exist: %1").arg(cwdString), false);
        return;
    }

    // The sandbox makes the working directory writable, so a model-supplied
    // workdir must stay inside the locations the sandbox allows writes to,
    // or the command would define its own sandbox boundary.
    if (const QString error = sandboxAccessError(cwd, /*isWrite=*/true);
            !error.isEmpty()) {
        done(Tr::tr("Error: %1").arg(error), false);
        return;
    }
    // Belt and braces: never make the home directory or a file system root
    // (or anything containing them) the writable sandbox location, e.g.
    // for a project opened there.
    if (sandboxed) {
        const QString resolvedCwd = resolvedPath(cwdString);
        const QString home = resolvedPath(QDir::homePath());
        if (resolvedCwd.isEmpty() || QFileInfo(resolvedCwd).isRoot()
            || (pathCovers(resolvedCwd, home)
                && !pathCovers(resolvedPath(QDir::tempPath()), resolvedCwd))) {
            done(Tr::tr("Error: the sandbox cannot make \"%1\" writable: it is (or "
                        "contains) the home directory or a file system root. Open a "
                        "project to run commands in its directory.")
                     .arg(cwdString),
                 false);
            return;
        }
    }

    int timeoutMs = arguments.value("timeout").toInt(kDefaultTimeoutMs);
    timeoutMs = qBound(1, timeoutMs, kMaxTimeoutMs);

    const BashSpec spec = bashSpec();
    if (!spec.error.isEmpty()) {
        done(Tr::tr("Error: %1").arg(spec.error), false);
        return;
    }

    // Environment for the process and the sandbox wrapper (the child starts
    // with no host environment); sandboxed commands drop editor credentials.
    QProcessEnvironment env = shellEnvironment();
    if (sandboxed) {
        env = withoutSecretVariables(env);
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
        // The display server sockets are masked by the sandbox (see
        // sandboxSpec()); do not point the command at them.
        env.remove(QStringLiteral("DISPLAY"));
        env.remove(QStringLiteral("WAYLAND_DISPLAY"));
        env.remove(QStringLiteral("XAUTHORITY"));
#endif
    }

    // Optionally confine the command to a sandbox (bwrap/sandbox-exec/MXC).
    // The wrapper is the program; the shell and command are its arguments (embedded in the Windows config).
    const SandboxSpec sandbox = sandboxed
            ? sandboxSpec(cwdString, env, spec, command, timeoutMs)
            : SandboxSpec{};
    if (!sandbox.error.isEmpty()) {
        done(Tr::tr("Error: %1").arg(sandbox.error), false);
        return;
    }

    auto *state = new BashState;
    m_state = state;

    // Run the command through Qt Creator's process stub when available (kill
    // the inferior over the control socket, report crashes; server/env file owned by the state).
    state->stubPath = findProcessStub();
    if (!state->stubPath.isEmpty()) {
        QString socketName;
#if defined(Q_OS_WIN)
        socketName = QStringLiteral("llama-bash-%1")
                         .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
#else
        // Keep the socket in a private 0700 dir (some systems do not check
        // socket permissions) and within sun_path (104 bytes on macOS); use QDir::tempPath().
        const Utils::FilePath templatePath =
            Utils::FilePath::fromString(
                QDir::tempPath() + QStringLiteral("/llama-bash-s-XXXXXX"));
        auto dirResult = Utils::TemporaryFilePath::create(templatePath, /* directory = */ true);
        if (dirResult)
            socketName = (*dirResult)->filePath().pathAppended(QStringLiteral("t")).toFSPathString();
        state->socketDir = dirResult ? std::move(*dirResult) : nullptr;
#endif
        if (!socketName.isEmpty()) {
            auto *server = new QLocalServer(state);
            if (server->listen(socketName)) {
                state->usedStub = true;
                state->socketName = socketName;
                state->envFilePath = writeEnvironmentFile(env, state);
                QObject::connect(server,
                                 &QLocalServer::newConnection,
                                 state,
                                 [state, server] {
                                     QLocalSocket *socket = server->nextPendingConnection();
                                     if (!socket)
                                         return;
                                     state->controlSocket = socket;
                                     QObject::connect(socket,
                                                      &QIODevice::readyRead,
                                                      state,
                                                      [state, socket] {
                                                          while (socket->canReadLine()) {
                                                              const QByteArray line
                                                                  = socket->readLine().trimmed();
                                                              if (line.startsWith("crash "))
                                                                  state->crashed = true;
                                                          }
                                                      });
                                 });
            } else {
                qCWarning(bashToolLog)
                    << "Cannot create stub control socket:" << server->errorString();
                delete server;
            }
        }
    }

    // Captures a copy of the output handler (std::function copies are
    // cheap); the setup handler itself must stay const-callable for
    // QProcessTask.
    const auto onSetup = [state, cwdString, env, spec, command,
                          sandbox, onOutput](QProcess &process) {
        // Kept for abort(): the process is owned by the task tree and
        // outlives the state's use of the pointer.
        state->process = &process;

        // Program and arguments: the shell and command, optionally wrapped in
        // the sandbox. Stub and plain QProcess paths must agree on the inferior, or the sandbox is bypassed.
        QString program = spec.program;
        QStringList arguments = {spec.executeFlag, command};
        if (!sandbox.program.isEmpty()) {
            program = sandbox.program;
            arguments = sandbox.commandIncluded
                    ? sandbox.arguments
                    : sandbox.arguments
                      + QStringList{spec.program, spec.executeFlag, command};
        }

#if defined(Q_OS_UNIX)
        // Its own session (and process group), so a timeout or an abort can
        // kill everything the command started, see killProcessGroup().
        process.setChildProcessModifier([] { ::setsid(); });
#endif
        process.setWorkingDirectory(cwdString);
        process.setProcessChannelMode(QProcess::MergedChannels);
        if (state->usedStub) {
            // The stub needs a plain environment; the inferior gets the
            // environment from the file passed with -e.
            process.setProcessEnvironment(QProcessEnvironment::systemEnvironment());
            process.setProgram(state->stubPath);
            // --wait must be passed explicitly (even empty): the option has
            // a default value, and a non-empty value makes the stub wait for
            // a key press before exiting.
            QStringList stubArguments = {QStringLiteral("-s"),
                                         state->socketName,
                                         QStringLiteral("-w"),
                                         cwdString,
                                         QStringLiteral("-e"),
                                         state->envFilePath,
                                         QStringLiteral("--wait"),
                                         QString(),
                                         QStringLiteral("--")};
            // The stub execs the first argument after "--" as the program,
            // so the program (shell, or sandbox wrapper) must lead.
            stubArguments += QStringList{program} + arguments;
            process.setArguments(stubArguments);
        } else {
            process.setProcessEnvironment(env);
            process.setProgram(program);
            process.setArguments(arguments);
        }

        // Live output: drain the merged channel as it arrives and report
        // the (truncated) tail.  The done handler appends whatever is left.
        if (onOutput) {
            // The process outlives the connection (the task tree owns it,
            // and the context object, state, is released with the tree).
            // The connection owns its own copy of the handler.
            QObject::connect(&process,
                             &QProcess::readyRead,
                             state,
                             [state, handler = onOutput, &process] {
                                 state->output +=
                                         QString::fromUtf8(process.readAllStandardOutput());
                                 handler(truncateOutput(state->output).content);
                             });
        }
    };

    // QCustomTask's done handler takes the task as const reference, but the
    // process is still alive and owned by the task tree at this point, so
    // casting away const to drain the output buffer is safe.
    const auto onProcessDone = [state](const QProcess &process, DoneWith) {
        QProcess *mutableProcess = const_cast<QProcess *>(&process);
        state->output += QString::fromUtf8(mutableProcess->readAllStandardOutput());
        state->processError = process.error();
        state->errorString = process.errorString();
        state->exitStatus = process.exitStatus();
        state->exitCode = process.exitCode();
    };

    const auto onTimeout = [state] {
        state->timedOut = true;
        // Kill the inferior (the shell) over the control socket; the stub
        // exits once the inferior is gone.
        if (state->controlSocket && state->controlSocket->isWritable()) {
            state->controlSocket->write("k", 1);
            state->controlSocket->flush();
        }
        // The task tree kills the process itself next, but not what the
        // command started in the background.
        killProcessGroup(state->process);
    };

    QTaskTree *tree = new QTaskTree;
    tree->setRecipe(Group{QProcessTask(onSetup, onProcessDone)
                              .withTimeout(std::chrono::milliseconds(timeoutMs), onTimeout)});

    // Builds the model-facing result from whatever the process managed to
    // produce, then reports it and cleans up.
    auto finish = [this, state, done = std::move(done), timeoutMs](DoneWith) mutable {
        m_state = nullptr;
        QStringList notes;
        bool ok = true;

        if (state->aborted) {
            ok = false;
            notes << Tr::tr("Command was stopped by the user.");
        } else if (state->timedOut) {
            ok = false;
            notes << Tr::tr("Command timed out after %1 ms. Retry with a larger "
                            "timeout if the command is expected to take longer.")
                          .arg(timeoutMs);
        } else if (!state->usedStub && state->processError == QProcess::FailedToStart) {
            ok = false;
            notes << Tr::tr("Failed to start the command: %1")
                          .arg(state->errorString.isEmpty()
                                   ? Tr::tr("unknown error")
                                   : state->errorString);
        } else if (state->crashed || state->exitStatus == QProcess::CrashExit) {
            ok = false;
            notes << Tr::tr("Command terminated abnormally (crashed).");
        } else if (state->exitCode != 0) {
            ok = false;
            notes << Tr::tr("Command exited with code %1.").arg(state->exitCode);
        }

        QString text;
        if (state->output.isEmpty()) {
            text = QStringLiteral("(no output)");
        } else {
            const TruncatedOutput truncated = truncateOutput(state->output);
            text = truncated.content;
            if (!truncated.note.isEmpty())
                notes.prepend(truncated.note);
        }

        if (!notes.isEmpty())
            text += QLatin1Char('\n') + QLatin1Char('\n') + notes.join(QLatin1Char('\n'));

        const QString result = text;
        const bool success = ok;
        state->deleteLater();

        done(result, success);
    };

    // Keep the tree alive until the recipe finished, then release it
    // together with the state.
    QObject::connect(tree,
                     &QTaskTree::done,
                     state,
                     [tree, finish](DoneWith result) mutable {
                         finish(result);
                         tree->deleteLater();
                     });
    tree->start();
}

QString BashTool::detailsMarkdown(const QJsonObject &arguments, const QString &result, bool ok) const
{
    Q_UNUSED(ok);
    const QString command = arguments.value("command").toString();
    // The command and its output go into one code block with a "$ " prompt
    // (terminal look); failures show in the output and X icon, so no error header.
    QString block = QStringLiteral("$ ") + command;
    if (!block.endsWith(QLatin1Char('\n')))
        block += QLatin1Char('\n');
    block += result;

    QString md;
    const QString workdir = arguments.value("workdir").toString();
    if (!workdir.isEmpty())
        md = Tr::tr("Working directory: %1\n\n").arg(workdir);
    md += codeFence(block, QStringLiteral("terminal"));
    return md;
}

QString BashTool::summaryPreview(const QJsonObject &arguments, const QString &result, bool ok) const
{
    Q_UNUSED(arguments);
    Q_UNUSED(ok);
    if (result.isEmpty())
        return {};

    // Show the *tail* of the output: the last lines usually carry the outcome
    // (summary lines, errors, final status); the ... line sits on top of the maxLines content lines.
    const int maxLines = toolPreviewLineCount();
    const QStringList lines = result.split(QLatin1Char('\n'));
    QString tail = result;
    if (lines.size() > maxLines)
        // The ... marks the earlier, omitted lines; the expand icon marks
        // that more details are available.
        tail = QStringLiteral("...\n") + lines.mid(lines.size() - maxLines).join(QLatin1Char('\n'));
    const int maxChars = previewCharLimit(maxLines);
    if (tail.size() > maxChars)
        tail = tail.left(maxChars - 1);
    return codeFence(tail, QStringLiteral("terminal"));
}

} // namespace LlamaCpp::Tools
