#include "tool_utils.h"

#include "factory.h"
#include "llamasettings.h"
#include "llamatr.h"
#include "mcpbridge.h"
#include "niubash.h"

#include <coreplugin/documentmanager.h>
#include <projectexplorer/project.h>
#include <projectexplorer/projectmanager.h>
#include <utils/filepath.h>

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QAction>
#include <QMenu>
#include <QPoint>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QWidget>

using namespace LlamaCpp;
using namespace ProjectExplorer;
using namespace Utils;

bool sandboxEnabled(Project *project)
{
    if (project)
        return LlamaProjectSettings(project).isSandboxEnabled();
    return settings().sandboxCommands();
}

static Qt::CaseSensitivity pathCaseSensitivity()
{
    // NTFS and the default APFS/HFS+ volumes are case-insensitive: ~/.SSH is
    // ~/.ssh there, so the path checks must not be fooled by the spelling.
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return Qt::CaseInsensitive;
#else
    return Qt::CaseSensitive;
#endif
}

QString cleanedPath(const QString &path)
{
    if (path.isEmpty())
        return {};
    const QString absolute = QDir::isAbsolutePath(path)
            ? path
            : QDir(toolsWorkingDirectory().toFSPathString()).absoluteFilePath(path);
    // cleanPath also turns native separators into '/'.
    QString cleaned = QDir::cleanPath(absolute);
    // cleanPath keeps ".." segments that climb above the root, while the
    // file system treats them as the root itself ("/../etc" is "/etc").
    qsizetype rootLength = 0;
    if (cleaned.startsWith(QLatin1Char('/')) && !cleaned.startsWith(QLatin1String("//")))
        rootLength = 1;
    else if (cleaned.size() >= 3 && cleaned.at(1) == QLatin1Char(':')
             && cleaned.at(2) == QLatin1Char('/'))
        rootLength = 3;
    if (rootLength > 0) {
        while (true) {
            const QStringView rest = QStringView(cleaned).mid(rootLength);
            if (rest == u"..")
                cleaned.remove(rootLength, 2);
            else if (rest.startsWith(u"../"))
                cleaned.remove(rootLength, 3);
            else
                break;
        }
    }
    return cleaned;
}

namespace {

// Parent of a cleaned absolute path; empty for a root ("/", "C:/").
QString parentOfCleaned(const QString &path)
{
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    if (slash < 0 || slash == path.size() - 1)
        return {}; // a root, or not an absolute path
    // Keep the separator of a root parent ("/x" -> "/", "C:/x" -> "C:/").
    if (slash == 0 || (slash == 2 && path.at(1) == QLatin1Char(':')))
        return path.left(slash + 1);
    return path.left(slash);
}

QString joinedPath(const QString &base, const QStringList &tail)
{
    if (tail.isEmpty())
        return base;
    return (base.endsWith(QLatin1Char('/')) ? base : base + QLatin1Char('/'))
         + tail.join(QLatin1Char('/'));
}

QString resolvedPathImpl(const QString &path, int depth)
{
    // Bounds symlink chains (and loops) - fail closed past it.
    constexpr int kMaxLinkDepth = 32;
    if (depth > kMaxLinkDepth)
        return {};

    QString existing = cleanedPath(path);
    QStringList tail; // the components below the deepest existing ancestor
    while (!existing.isEmpty()) {
        const QFileInfo info(existing);
        if (info.exists()) {
            const QString canonical = info.canonicalFilePath();
            if (canonical.isEmpty())
                return {};
            return joinedPath(canonical, tail);
        }
        // A dangling link: a write through it creates its target, so
        // continue with the target (relative targets are resolved by
        // QFileInfo against the link's directory).
        QString target;
        if (info.isSymbolicLink())
            target = info.symLinkTarget();
#if defined(Q_OS_WIN)
        else if (info.isJunction())
            target = info.junctionTarget();
#endif
        if (!target.isEmpty())
            return resolvedPathImpl(joinedPath(QDir::cleanPath(target), tail), depth + 1);

        const QString parent = parentOfCleaned(existing);
        if (parent.isEmpty())
            return joinedPath(existing, tail); // nothing exists, not even the root
        tail.prepend(existing.mid(parent.size() + (parent.endsWith(QLatin1Char('/')) ? 0 : 1)));
        existing = parent;
    }
    return {};
}

// Both spellings of a location: lexically cleaned and with links resolved
// (when resolvable), without duplicates.
QStringList pathSpellings(const QString &path)
{
    QStringList spellings;
    const QString lexical = cleanedPath(path);
    if (!lexical.isEmpty())
        spellings << lexical;
    const QString resolved = resolvedPathImpl(path, 0);
    if (!resolved.isEmpty() && resolved.compare(lexical, pathCaseSensitivity()) != 0)
        spellings << resolved;
    return spellings;
}

bool coveredByAny(const QStringList &prefixes, const QString &path)
{
    if (path.isEmpty())
        return false;
    for (const QString &prefix : prefixes)
        if (pathCovers(prefix, path))
            return true;
    return false;
}

// Sandbox settings dir entries, cleaned: trimmed, '~' expanded, made absolute.
// Drops empty entries, relative paths, filesystem roots, and duplicates.
QStringList cleanSandboxDirs(const QStringList &raw)
{
    QStringList result;
    const QString home = QDir::homePath();
    for (const QString &entry : raw) {
        QString dir = entry.trimmed();
        if (dir.isEmpty())
            continue;
        if (dir == QLatin1String("~"))
            dir = home;
        else if (dir.startsWith(QLatin1String("~/")))
            dir = home + dir.mid(1);
        if (!QDir::isAbsolutePath(dir))
            continue;
        dir = QDir::cleanPath(dir);
        if (QFileInfo(dir).isRoot())
            continue;
        if (!result.contains(dir))
            result << dir;
    }
    return result;
}

// A path component as the file system sees it: on Windows, trailing dots
// and spaces are dropped (".git." opens ".git") and so is an NTFS stream
// suffix (".git::$INDEX_ALLOCATION" is the .git directory itself).
QString effectiveComponent(const QString &component)
{
#if defined(Q_OS_WIN)
    QString effective = component;
    if (const int colon = effective.indexOf(QLatin1Char(':')); colon >= 0)
        effective.truncate(colon);
    while (effective.endsWith(QLatin1Char('.')) || effective.endsWith(QLatin1Char(' ')))
        effective.chop(1);
    return effective;
#else
    return component;
#endif
}

#if defined(Q_OS_WIN)
// Device paths (\\?\C:\..., \\.\...) and administrative shares
// (\\localhost\C$\...) reach local files under spellings the path checks
// cannot relate to the local ones.
bool isDeviceOrAdminSharePath(const QString &cleaned)
{
    if (cleaned.startsWith(QLatin1String("//?/")) || cleaned.startsWith(QLatin1String("//./")))
        return true;
    if (!cleaned.startsWith(QLatin1String("//")))
        return false;
    const QStringList parts = cleaned.mid(2).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    return parts.size() >= 2 && parts.at(1).endsWith(QLatin1Char('$'));
}
#endif

} // namespace

QString resolvedPath(const QString &path)
{
    return resolvedPathImpl(path, 0);
}

bool pathCovers(const QString &prefix, const QString &path)
{
    if (prefix.isEmpty() || path.isEmpty())
        return false;
    const QString cleanPrefix = QDir::cleanPath(prefix);
    const QString cleanPath = QDir::cleanPath(path);
    const Qt::CaseSensitivity cs = pathCaseSensitivity();
    return cleanPath.compare(cleanPrefix, cs) == 0
            || cleanPath.startsWith(cleanPrefix.endsWith(QLatin1Char('/'))
                                            ? cleanPrefix
                                            : cleanPrefix + QLatin1Char('/'),
                                    cs);
}

// Credential locations that sandboxed tools must not read, mirroring (and
// extending) the denyRead defaults of the pi sandbox extension.
QList<SecretReadPath> secretReadPaths()
{
    const QString home = QDir::homePath();
    QList<SecretReadPath> paths = {
        { home + QStringLiteral("/.ssh"), false },
        { home + QStringLiteral("/.aws"), false },
        { home + QStringLiteral("/.gnupg"), false },
        { home + QStringLiteral("/.kube"), false },
        { home + QStringLiteral("/.netrc"), true },
        { home + QStringLiteral("/.git-credentials"), true },
        { home + QStringLiteral("/.config/gh"), false },
        { home + QStringLiteral("/.config/gcloud"), false },
        { home + QStringLiteral("/.docker/config.json"), true },
        { home + QStringLiteral("/.npmrc"), true },
        { home + QStringLiteral("/.pypirc"), true },
        { home + QStringLiteral("/.azure"), false },
        { home + QStringLiteral("/.password-store"), false },
        { home + QStringLiteral("/.local/share/keyrings"), false },
        { home + QStringLiteral("/.cargo/credentials.toml"), true },
        { home + QStringLiteral("/.gem/credentials"), true },
    };
#if defined(Q_OS_WIN)
    // DPAPI master keys and the Credential Manager stores.
    const QString appData = qEnvironmentVariable("APPDATA");
    if (!appData.isEmpty()) {
        paths << SecretReadPath{ QDir::fromNativeSeparators(appData)
                                     + QStringLiteral("/Microsoft/Credentials"),
                                 false }
              << SecretReadPath{ QDir::fromNativeSeparators(appData)
                                     + QStringLiteral("/Microsoft/Protect"),
                                 false };
    }
    const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
    if (!localAppData.isEmpty())
        paths << SecretReadPath{ QDir::fromNativeSeparators(localAppData)
                                     + QStringLiteral("/Microsoft/Credentials"),
                                 false };
#endif
    return paths;
}

QStringList sandboxDenyReadDirs()
{
    return cleanSandboxDirs(settings().sandboxDenyReadDirs());
}

QList<SecretReadPath> denyReadPaths()
{
    QList<SecretReadPath> paths = secretReadPaths();
    for (const QString &dir : sandboxDenyReadDirs())
        paths << SecretReadPath{ dir, /* isFile = */ false };
    return paths;
}

QStringList sandboxWritableDirs()
{
    return cleanSandboxDirs(settings().sandboxWritableDirs());
}

QStringList sandboxReadOnlyDirs()
{
    return cleanSandboxDirs(settings().sandboxReadOnlyDirs());
}

bool sandboxAllowsNetwork()
{
    return settings().sandboxAllowNetwork();
}

bool sandboxProtectsGitDirs()
{
    return settings().sandboxProtectGitDirs();
}

QStringList secretPathSpellings()
{
    QStringList spellings;
    // The user-configured deny-read directories are protected like the
    // built-in credential locations, so the file tools honour them here.
    for (const SecretReadPath &secret : denyReadPaths())
        spellings << pathSpellings(secret.path);
    return spellings;
}

bool isSecretPath(const QString &path, const QStringList &secretSpellings)
{
    const QString lexical = cleanedPath(path);
    if (coveredByAny(secretSpellings, lexical))
        return true;
    // A link into a credential location, or a path through one.
    const QString resolved = resolvedPath(lexical);
    return resolved.isEmpty() ? false : coveredByAny(secretSpellings, resolved);
}

bool isSecretPath(const QString &path)
{
    return isSecretPath(path, secretPathSpellings());
}

QStringList secretPathsInside(const QString &root)
{
    QStringList relative;
    const QStringList rootSpellings = pathSpellings(root);
    for (const QString &secret : secretPathSpellings()) {
        for (const QString &base : rootSpellings) {
            if (!pathCovers(base, secret) || pathCovers(secret, base))
                continue;
            const QString rel = secret.mid(base.size()
                                           + (base.endsWith(QLatin1Char('/')) ? 0 : 1));
            if (!rel.isEmpty() && !relative.contains(rel))
                relative << rel;
        }
    }
    return relative;
}

// Which protected component the path carries (case-insensitive); the
// legacy *.user* files are no longer protected (they live in .qtcreator).
enum class ProtectedWriteKind
{
    None,
    Git,
    QtCreator,
};

static ProtectedWriteKind protectedWriteKind(const QString &path)
{
    const QStringList components
        = cleanedPath(path).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &component : components) {
        const QString effective = effectiveComponent(component);
        if (effective.compare(QLatin1String(".git"), Qt::CaseInsensitive) == 0)
            return ProtectedWriteKind::Git;
        if (effective.compare(QLatin1String(".qtcreator"), Qt::CaseInsensitive) == 0)
            return ProtectedWriteKind::QtCreator;
    }
    return ProtectedWriteKind::None;
}

bool isProtectedWritePath(const QString &path)
{
    const ProtectedWriteKind kind = protectedWriteKind(path);
    if (kind == ProtectedWriteKind::None)
        return false;
    // .git only while the setting is on (git must work by default);
    // .qtcreator always (it holds the sandbox settings themselves).
    return kind == ProtectedWriteKind::QtCreator || sandboxProtectsGitDirs();
}

QStringList protectedSubpaths(const QString &dir)
{
    QStringList result;
    // .git only while its protection is on; .qtcreator always (it holds
    // the project settings, including the sandbox setting itself).
    for (const QString &name : { QStringLiteral(".git"), QStringLiteral(".qtcreator") }) {
        if (name == QStringLiteral(".git") && !sandboxProtectsGitDirs())
            continue;
        const QString path = QDir::cleanPath(dir + QLatin1Char('/') + name);
        if (QFileInfo::exists(path))
            result << path;
    }
    return result;
}

bool isSecretEnvironmentVariable(const QString &name)
{
    const QString upper = name.toUpper();
    static const QStringList exact = {
        QStringLiteral("GITHUB_TOKEN"), QStringLiteral("GH_TOKEN"),
        QStringLiteral("HF_TOKEN"), QStringLiteral("NPM_TOKEN"),
        QStringLiteral("SSH_AUTH_SOCK"), QStringLiteral("GPG_AGENT_INFO"),
        QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
    };
    static const QStringList prefixes = {
        QStringLiteral("AWS_"), QStringLiteral("AZURE_"), QStringLiteral("OPENAI"),
        QStringLiteral("ANTHROPIC"), QStringLiteral("GOOGLE_API"),
        QStringLiteral("GEMINI"), QStringLiteral("HUGGING"),
    };
    static const QStringList suffixes = {
        QStringLiteral("_KEY"), QStringLiteral("_TOKEN"), QStringLiteral("_APIKEY"),
        QStringLiteral("_PAT"), QStringLiteral("_CREDENTIALS"),
    };
    static const QStringList fragments = {
        QStringLiteral("SECRET"), QStringLiteral("PASSWORD"), QStringLiteral("PASSWD"),
        QStringLiteral("API_KEY"), QStringLiteral("ACCESS_KEY"), QStringLiteral("AUTH_TOKEN"),
    };
    if (exact.contains(upper))
        return true;
    for (const QString &prefix : prefixes)
        if (upper.startsWith(prefix))
            return true;
    for (const QString &suffix : suffixes)
        if (upper.endsWith(suffix))
            return true;
    for (const QString &fragment : fragments)
        if (upper.contains(fragment))
            return true;
    return false;
}

QProcessEnvironment withoutSecretVariables(const QProcessEnvironment &env)
{
    QProcessEnvironment result = env;
    for (const QString &key : env.keys())
        if (isSecretEnvironmentVariable(key))
            result.remove(key);
    return result;
}

FilePath toolsWorkingDirectory()
{
    // An explicit override (set from the chat welcome screen or the settings
    // page) wins over the project-derived directory.
    const QString override = settings().workingDirectory.value();
    if (!override.isEmpty())
        return FilePath::fromUserInput(override);
    return defaultToolsWorkingDirectory();
}

FilePath defaultToolsWorkingDirectory()
{
    FilePath cwd = Core::DocumentManager::projectsDirectory();
    if (const Project *project = ProjectManager::startupProject())
        cwd = project->projectDirectory();
    return cwd;
}

void setToolsWorkingDirectory(const QString &dir)
{
    // Choosing the directory the tools already default to clears the override
    // instead of pinning a copy, so it keeps tracking project changes.
    if (cleanedPath(dir) == cleanedPath(defaultToolsWorkingDirectory().toFSPathString()))
        settings().workingDirectory.setValue(QString());
    else
        settings().workingDirectory.setValue(dir);
    settings().writeSettings();
}

bool execWorkingDirectoryResetMenu(QWidget *parent, const QPoint &pos)
{
    QMenu menu(parent);
    // "Reset to Project Directory" clears the override (empty = the startup
    // project's dir, tracking changes); "Reset to Default Projects Directory" pins it.
    auto *resetToProject = new QAction(Tr::tr("Reset to Project Directory"), &menu);
    resetToProject->setToolTip(Tr::tr(
        "Clear the working directory override: the tools run in the startup "
        "project's directory (or the default projects directory when no "
        "project is open)."));
    // Without a project there is nothing to reset to: the override would
    // fall back to the default projects directory (the other entry).
    resetToProject->setEnabled(ProjectManager::startupProject() != nullptr);
    auto *resetToDefault = new QAction(Tr::tr("Reset to Default Projects Directory"), &menu);
    resetToDefault->setToolTip(Tr::tr(
        "Use the default projects directory, the setting the new projects "
        "are created in."));
    menu.addActions({resetToProject, resetToDefault});
    const QAction *chosen = menu.exec(pos);
    if (!chosen)
        return false;
    if (chosen == resetToProject)
        settings().workingDirectory.setValue(QString());
    else
        settings().workingDirectory.setValue(
            Core::DocumentManager::projectsDirectory().toUserOutput());
    settings().writeSettings();
    return true;
}

bool execBashResetMenu(QWidget *parent, const QPoint &pos)
{
    QMenu menu(parent);
    // "Reset to Git Bash" clears the setting (empty = the default bash, then
    // Git for Windows); "Reset to niubash" pins the only bash that runs sandboxed.
    auto *resetToGitBash = new QAction(Tr::tr("Reset to Git Bash"), &menu);
    resetToGitBash->setToolTip(Tr::tr(
        "Clear the bash override: the bash tool uses the default bash, "
        "Git Bash (a recognized bash on the PATH, then the one shipped "
        "with Git for Windows)."));
    auto *resetToNiubash = new QAction(Tr::tr("Reset to niubash"), &menu);
    resetToNiubash->setToolTip(Tr::tr(
        "Use the downloaded niubash, a native MSYS2-free Bash that - unlike "
        "Git Bash - can run in the Windows sandbox."));
    // Nothing to reset to while the release is not installed.
    resetToNiubash->setEnabled(Tools::Niubash::isDownloaded());
    menu.addActions({resetToGitBash, resetToNiubash});
    const QAction *chosen = menu.exec(pos);
    if (!chosen)
        return false;
    if (chosen == resetToGitBash)
        settings().bashPath.setValue(QString());
    else
        settings().bashPath.setValue(Tools::Niubash::downloadedPath().toUserOutput());
    settings().writeSettings();
    return true;
}

QString sandboxAccessError(const FilePath &path, bool isWrite)
{
    Project *project = ProjectManager::startupProject();
    if (!sandboxEnabled(project))
        return {};

    // Both the lexical and the link-resolved spelling are checked: ".."
    // segments and symlinks/junctions must not walk out of an allowed location.
    const QString p = path.toFSPathString();
    const QString lexical = cleanedPath(p);
    const QString resolved = resolvedPath(lexical);

#if defined(Q_OS_WIN)
    if (isDeviceOrAdminSharePath(lexical) || isDeviceOrAdminSharePath(resolved))
        return Tr::tr(
                   "Accessing \"%1\" is not allowed: device paths and administrative "
                   "shares are not accessible inside the sandbox.")
                .arg(p);
#endif

    if (isWrite) {
        // The working directory (the project's dir, or the override / projects
        // dir) is writable, matching the bash sandbox.
        QStringList roots;
        roots << pathSpellings(toolsWorkingDirectory().toFSPathString());
        roots << pathSpellings(QDir::tempPath());
        // Extra writable directories from the Sandbox settings page.
        for (const QString &dir : sandboxWritableDirs())
            roots << pathSpellings(dir);
        // An unresolvable path (a link loop) fails closed.
        if (!coveredByAny(roots, lexical) || !coveredByAny(roots, resolved))
            return Tr::tr(
                       "Writing to \"%1\" is not allowed: the sandbox only permits "
                       "writes inside the working directory, temporary locations "
                       "and the extra writable directories from the Sandbox "
                       "settings.")
                .arg(p);
        // .qtcreator (the project settings, including the sandbox setting)
        // is always protected; .git as well while its protection is on.
        const ProtectedWriteKind lexicalKind = protectedWriteKind(lexical);
        const ProtectedWriteKind resolvedKind = protectedWriteKind(resolved);
        if (isProtectedWritePath(lexical) || isProtectedWritePath(resolved)) {
            const bool gitHit = sandboxProtectsGitDirs()
                    && (lexicalKind == ProtectedWriteKind::Git
                        || resolvedKind == ProtectedWriteKind::Git);
            if (gitHit)
                return Tr::tr(
                           "Writing to \"%1\" is not allowed: .git directories "
                           "are protected inside the sandbox (\"Protect .git "
                           "directories\" is on).")
                        .arg(p);
            return Tr::tr(
                       "Writing to \"%1\" is not allowed: .qtcreator "
                       "directories hold the project settings, including the "
                       "sandbox settings themselves, and are protected inside "
                       "the sandbox.")
                    .arg(p);
        }
        const QStringList secrets = secretPathSpellings();
        if (coveredByAny(secrets, lexical) || coveredByAny(secrets, resolved))
            return Tr::tr(
                       "Writing to \"%1\" is not allowed: credential locations "
                       "are protected inside the sandbox.")
                    .arg(p);
        return {};
    }

    const QStringList secrets = secretPathSpellings();
    if (coveredByAny(secrets, lexical) || coveredByAny(secrets, resolved))
        return Tr::tr(
                   "Reading \"%1\" is not allowed: credential locations "
                   "are not readable inside the sandbox.")
                .arg(p);
    return {};
}

QStringList effectiveEnabledTools()
{
    QStringList enabled = settings().enabledToolsList();
    for (const QString &name : LlamaCpp::ToolFactory::instance().creatorsList()) {
        if (LlamaCpp::McpBridge::instance().isMcpTool(name))
            continue; // remote tools have their own opt-in list
        if (!enabled.contains(name))
            enabled << name;
    }
    return enabled;
}

FilePath absoluteWorkingPath(const FilePath &relPath)
{
    // Cleaned, so ".." segments are resolved here and not by the file
    // system after the sandbox checks looked at the path.
    const auto cleaned = [](const FilePath &path) {
        return path.isLocal() && !path.isEmpty()
                   ? FilePath::fromString(cleanedPath(path.toFSPathString()))
                   : path.cleanPath();
    };
    if (relPath.isAbsolutePath())
        return cleaned(relPath);
    return cleaned(toolsWorkingDirectory().pathAppended(relPath.path()));
}

QString notFoundError(const QString &what, const FilePath &input, const FilePath &resolved)
{
    if (input.isEmpty() || input.isAbsolutePath())
        return Tr::tr("%1 does not exist: %2").arg(what, resolved.toUserOutput());
    return Tr::tr("%1 \"%2\" was not found in the working directory \"%3\".")
            .arg(what, input.toUserOutput(), toolsWorkingDirectory().toUserOutput());
}

QString codeLanguageFor(const QString &filePath)
{
    const QString fileName = QFileInfo(filePath).fileName().toLower();
    const QString suffix = QFileInfo(filePath).suffix().toLower();
    if (fileName == "cmakelists.txt" || suffix == "cmake")
        return QStringLiteral("cmake");
    if (suffix == "cpp" || suffix == "cc" || suffix == "cxx" || suffix == "c++")
        return QStringLiteral("cpp");
    if (suffix == "h" || suffix == "hpp" || suffix == "hxx")
        return QStringLiteral("cpp");
    if (suffix == "py")
        return QStringLiteral("python");
    if (suffix == "js" || suffix == "jsx")
        return QStringLiteral("javascript");
    if (suffix == "ts" || suffix == "tsx")
        return QStringLiteral("typescript");
    if (suffix == "json")
        return QStringLiteral("json");
    if (suffix == "xml")
        return QStringLiteral("xml");
    // SVG has no dedicated syntax definition; XML highlighting reads fine.
    if (suffix == "svg")
        return QStringLiteral("xml");
    if (suffix == "mmd" || suffix == "mermaid")
        return QStringLiteral("mermaid");
    if (suffix == "yaml" || suffix == "yml")
        return QStringLiteral("yaml");
    if (suffix == "md")
        return QStringLiteral("markdown");
    if (suffix == "html")
        return QStringLiteral("html");
    if (suffix == "css")
        return QStringLiteral("css");
    if (suffix == "sh" || suffix == "bash")
        return QStringLiteral("bash");
    if (suffix == "pro")
        return QStringLiteral("text");
    if (suffix == "qml")
        return QStringLiteral("javascript");
    if (suffix == "sql")
        return QStringLiteral("sql");
    if (suffix == "rs")
        return QStringLiteral("rust");
    if (suffix == "go")
        return QStringLiteral("go");
    if (suffix == "java")
        return QStringLiteral("java");
    if (suffix == "rb")
        return QStringLiteral("ruby");
    if (suffix == "php")
        return QStringLiteral("php");
    if (suffix == "swift")
        return QStringLiteral("swift");
    if (suffix == "kt" || suffix == "kts")
        return QStringLiteral("kotlin");
    return QStringLiteral("text");
}

namespace {

const QSet<QChar> kValidJsonEscapes{'"', '\\', '/', 'b', 'f', 'n', 'r', 't', 'u'};

bool isJsonControlCharacter(QChar c)
{
    return c.unicode() >= 0x00 && c.unicode() <= 0x1f;
}

QString escapeJsonControlCharacter(QChar c)
{
    switch (c.unicode()) {
    case '\b':
        return QStringLiteral("\\b");
    case '\f':
        return QStringLiteral("\\f");
    case '\n':
        return QStringLiteral("\\n");
    case '\r':
        return QStringLiteral("\\r");
    case '\t':
        return QStringLiteral("\\t");
    default:
        return QStringLiteral("\\u%1").arg(static_cast<int>(c.unicode()), 4, 16, QChar('0'));
    }
}

} // namespace

QString repairJson(const QString &json)
{
    QString repaired;
    repaired.reserve(json.size());
    bool inString = false;
    for (int i = 0; i < json.size(); ++i) {
        const QChar ch = json.at(i);

        if (!inString) {
            repaired.append(ch);
            if (ch == QLatin1Char('"'))
                inString = true;
            continue;
        }

        if (ch == QLatin1Char('"')) {
            repaired.append(ch);
            inString = false;
            continue;
        }

        if (ch == QLatin1Char('\\')) {
            const QChar next = (i + 1 < json.size()) ? json.at(i + 1) : QChar();
            if (next.isNull()) {
                repaired.append(QLatin1String("\\\\")); // dangling backslash
                continue;
            }
            if (next == QLatin1Char('u')) {
                const QString digits = json.mid(i + 2, 4);
                bool isHex = digits.size() == 4;
                for (const QChar d : digits) {
                    if (!QLatin1String("0123456789abcdefABCDEF").contains(d)) {
                        isHex = false;
                        break;
                    }
                }
                if (isHex) {
                    repaired.append(QStringLiteral("\\u"));
                    repaired.append(digits);
                    i += 5;
                    continue;
                }
            }
            if (kValidJsonEscapes.contains(next)) {
                repaired.append(QLatin1Char('\\'));
                repaired.append(next);
                ++i;
                continue;
            }
            repaired.append(QLatin1String("\\\\")); // invalid escape: keep literal backslash
            continue;
        }

        repaired.append(isJsonControlCharacter(ch) ? escapeJsonControlCharacter(ch) : ch);
    }
    return repaired;
}

QString toolCallSignature(const QString &name, const QString &arguments)
{
    // Normalize the arguments so whitespace differences do not hide a repeat.
    QString args = arguments.trimmed();
    QJsonDocument doc = QJsonDocument::fromJson(args.toUtf8());
    if (!doc.isObject()) {
        // Small models emit malformed JSON; run the same repair the tool
        // execution path applies so variants of the same broken call converge.
        const QString repaired = repairJson(args);
        if (repaired != args)
            doc = QJsonDocument::fromJson(repaired.toUtf8());
    }
    if (doc.isObject())
        args = QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
    return name + QLatin1Char('\n') + args;
}

QSet<QString> callSimilarityTokens(const QString &signature)
{
    // Lowercase, collapse digit runs to '#' (so tt474/tt475/tt482 converge), then keep letter
    // tokens of any script ('#' included, so "tt#" stays one token). Non-ASCII letters are
    // kept, so calls differing only in a non-ASCII character are not mistaken for duplicates.
    static const QRegularExpression kDigits(QStringLiteral("[0-9]+"));
    static const QRegularExpression kToken(QStringLiteral("[\\p{L}#]+"));
    QString normalized = signature.toLower();
    normalized.replace(kDigits, QStringLiteral("#"));
    QSet<QString> tokens;
    auto match = kToken.globalMatch(normalized);
    while (match.hasNext())
        tokens.insert(match.next().captured());
    return tokens;
}

double callSimilarity(const QString &a, const QString &b)
{
    QSet<QString> tokensA = callSimilarityTokens(a);
    QSet<QString> tokensB = callSimilarityTokens(b);
    if (tokensA.isEmpty() && tokensB.isEmpty())
        return 1.0;
    // unite()/intersect() mutate in place in Qt 6 - work on copies.
    QSet<QString> unionSet = tokensA;
    unionSet.unite(tokensB);
    if (unionSet.isEmpty())
        return 1.0;
    QSet<QString> intersection = tokensA;
    intersection.intersect(tokensB);
    return double(intersection.size()) / double(unionSet.size());
}
