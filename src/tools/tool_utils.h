#pragma once

#include <QPoint>
#include <QList>
#include <QProcessEnvironment>
#include <QSet>
#include <QString>
#include <QStringList>

class QWidget;

namespace Utils {
class FilePath;
}

namespace ProjectExplorer {
class Project;
}

//! True when the sandbox is enabled (global or per-project setting; same
//! resolution on all platforms, including Windows).
bool sandboxEnabled(ProjectExplorer::Project *project);

//! True when \a path equals \a prefix or is located inside it. Both are
//! lexically cleaned first; the comparison is case-insensitive on Windows
//! and macOS. An empty prefix covers nothing.
bool pathCovers(const QString &prefix, const QString &path);

//! Lexically normalized absolute spelling of \a path ('/' separators, "."
//! and ".." resolved); a relative path is taken relative to the tools
//! working directory. Links are not resolved, see resolvedPath().
QString cleanedPath(const QString &path);

//! \a path with symlinks and junctions resolved; a dangling link is followed
//! to its target. Empty when the path cannot be resolved (link loop).
QString resolvedPath(const QString &path);

//! True for paths the sandbox does not let tools write to: any component
//! named .qtcreator (always) or .git (while its protection is on).
bool isProtectedWritePath(const QString &path);

//! The existing protected locations directly inside \a dir (dir/.qtcreator,
//! and dir/.git while its protection is on) for the sandboxes to mount read-only.
QStringList protectedSubpaths(const QString &dir);

//! A credential location that sandboxed tools must not read.
struct SecretReadPath
{
    QString path;
    bool isFile = false; //!< true for file locations (e.g. ~/.netrc),
                         //!< false for directories
};

//! Credential locations (directories and files) that sandboxed tools must
//! not read.
QList<SecretReadPath> secretReadPaths();

//! The user-configured deny-read directories (Sandbox settings page), cleaned
//! to absolute paths; empty, relative and root entries dropped, duplicates removed.
QStringList sandboxDenyReadDirs();

//! The full deny-read set: the built-in credential locations plus the
//! user-configured deny-read directories. Everything it covers is
//! unreadable and unwritable by the sandboxed tools.
QList<SecretReadPath> denyReadPaths();

//! The user-configured writable directories (Sandbox settings page): extra
//! locations the sandboxed tools may write to, on top of the working
//! directory and the temporary locations (cleaned, see sandboxDenyReadDirs).
QStringList sandboxWritableDirs();

//! The user-configured read-only directories (Sandbox settings page); only the
//! Windows process container restricts reads, so this takes effect on Windows.
QStringList sandboxReadOnlyDirs();

//! True when sandboxed bash commands may use the network (Sandbox settings
//! page); false by default, in which case the sandbox blocks all network
//! access.
bool sandboxAllowsNetwork();

//! True when the sandbox protects .git directories from writes (Sandbox
//! settings page); off by default, so git works on the project.
bool sandboxProtectsGitDirs();

//! The deny-read locations (the built-in credential locations plus the
//! user-configured deny-read directories) in both spellings (cleaned and
//! link-resolved), for repeated isSecretPath() checks.
QStringList secretPathSpellings();

//! True when \a path (in its cleaned or its link-resolved spelling) lies in
//! one of the deny-read locations \a secretSpellings.
bool isSecretPath(const QString &path, const QStringList &secretSpellings);
bool isSecretPath(const QString &path);

//! The credential locations below \a root, relative to it ('/'
//! separators), e.g. ".ssh" for the home directory; used to exclude them
//! from recursive searches.
QStringList secretPathsInside(const QString &root);

//! True for environment variable names that typically carry credentials
//! (*_KEY, *_TOKEN, *SECRET*, *PASSWORD*, AWS_*, OPENAI*, ...) or agent
//! sockets (SSH_AUTH_SOCK, DBUS_SESSION_BUS_ADDRESS, ...); case-insensitive.
bool isSecretEnvironmentVariable(const QString &name);

//! \a env without the variables isSecretEnvironmentVariable() matches; the
//! environment sandboxed commands get.
QProcessEnvironment withoutSecretVariables(const QProcessEnvironment &env);

//! The directory the tools operate in: the startup project directory when a
//! project is open, otherwise the default projects directory.
Utils::FilePath toolsWorkingDirectory();

//! The directory the tools would operate in without an explicit override:
//! the startup project's directory when a project is open, otherwise the
//! default projects directory.
Utils::FilePath defaultToolsWorkingDirectory();

//! Stores \a dir as the tools' working-directory override, or clears the
//! override when \a dir is the default (so it keeps tracking project changes).
void setToolsWorkingDirectory(const QString &dir);

//! Working-directory reset menu: "Reset to Project Directory" clears the override
//! (tools track the startup project), "Reset to Default Projects Directory" pins it.
//! Returns true when an entry was chosen and applied.
bool execWorkingDirectoryResetMenu(QWidget *parent, const QPoint &pos);

//! Bash reset menu (Windows only): "Reset to Git Bash" clears the bash setting,
//! "Reset to niubash" pins the only bash that runs in the Windows sandbox
//! (disabled while not installed). Returns true when an entry was applied.
bool execBashResetMenu(QWidget *parent, const QPoint &pos);

//! Model-facing error when the (enabled) sandbox forbids \a isWrite access to
//! \a path; empty when allowed or the sandbox is disabled. Mirrors the bash
//! sandbox; both the cleaned and the link-resolved spelling of \a path are checked.
QString sandboxAccessError(const Utils::FilePath &path, bool isWrite);

//! The effectively enabled local tools: the stored EnabledToolsList plus every
//! registered tool it does not know (new tools are enabled by default; a tool
//! the user disabled stays disabled). Remote (MCP) tools are not in this list.
QStringList effectiveEnabledTools();

/*! Resolves \a relPath against the tools' working directory. Relative paths
    are never looked up anywhere else: a missing file is reported as such
    (notFoundError), not silently resolved elsewhere. */
Utils::FilePath absoluteWorkingPath(const Utils::FilePath &relPath);

/*! The "not found" error for a tool path: names the working directory when
    \a input was relative (where it was looked for); plain "does not exist"
    for absolute or empty input. \a what is the kind of thing, e.g. "file". */
QString notFoundError(const QString &what, const Utils::FilePath &input, const Utils::FilePath &resolved);

//! Syntax-highlighting language for a fenced code block showing \a filePath,
//! derived from the file suffix; SVG maps to "xml".
QString codeLanguageFor(const QString &filePath);

/*! Repairs the two JSON string-literal malformations small models produce
    most often: escapes raw control characters in strings and doubles
    backslashes before invalid escapes. Structural problems are not repaired. */
QString repairJson(const QString &json);

//! Normalized tool-call signature (name + canonicalized arguments) for loop detection:
//! whitespace and repairable JSON malformations do not hide a repeat.
QString toolCallSignature(const QString &name, const QString &arguments);

//! Token set of a tool-call signature for fuzzy comparison: lowercased, digit runs
//! collapsed to '#', split on non-letter characters (letters of any script are kept).
QSet<QString> callSimilarityTokens(const QString &signature);

//! Jaccard similarity (0..1) of two tool-call signatures' token sets.
double callSimilarity(const QString &a, const QString &b);

//! Repeated-tool-call loop detector (one per conversation, not thread-safe): keeps the recent
//! call signatures and reports a recorded signature's occurrence count, plus the size of the
//! *near-duplicate cluster* a signature belongs to (similarity >= kClusterSimilarity).
class ToolCallLoopDetector
{
public:
    static constexpr int kDefaultWindow = 12; //!< recent calls kept
    static constexpr int kDefaultRepeatLimit = 3; //!< occurrence count that means "stuck"
    static constexpr int kDefaultFuzzyRepeatLimit = 5; //!< near-duplicate cluster size that is suspicious
    static constexpr double kClusterSimilarity = 0.9; //!< token similarity that counts as "the same call"

    ToolCallLoopDetector(int window = kDefaultWindow, int repeatLimit = kDefaultRepeatLimit,
                         int fuzzyRepeatLimit = kDefaultFuzzyRepeatLimit)
        : m_window(window), m_repeatLimit(repeatLimit), m_fuzzyRepeatLimit(fuzzyRepeatLimit)
    {}

    //! Records \a signature and returns its 1-based occurrence count within the window;
    //! a count >= repeatLimit() means the model is stuck on this call.
    int record(const QString &signature)
    {
        const int count = int(m_recent.count(signature)) + 1;
        m_recent.append(signature);
        while (m_recent.size() > m_window)
            m_recent.removeFirst();
        return count;
    }

    //! Number of recent calls (after record(), so including \a signature itself) that are
    //! near-duplicates of it; a count >= fuzzyRepeatLimit() means the model is stuck.
    int clusterSize(const QString &signature) const
    {
        int count = 0;
        for (const QString &recent : m_recent) {
            if (recent == signature || callSimilarity(signature, recent) >= kClusterSimilarity)
                ++count;
        }
        return count;
    }

    //! The recent signatures, oldest first (for the decision model's state text).
    QStringList recentCalls() const { return m_recent; }

    int repeatLimit() const { return m_repeatLimit; }
    int fuzzyRepeatLimit() const { return m_fuzzyRepeatLimit; }

private:
    int m_window;
    int m_repeatLimit;
    int m_fuzzyRepeatLimit;
    QStringList m_recent;
};
