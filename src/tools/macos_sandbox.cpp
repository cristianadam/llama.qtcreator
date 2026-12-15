#include "macos_sandbox.h"

#include "tool_utils.h"

#include <QDir>

namespace LlamaCpp::Tools {

namespace {

// Escapes a path for use inside a double-quoted sandbox-exec profile string.
QString profileString(const QString &path)
{
    QString escaped = path;
    escaped.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    escaped.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return escaped;
}

} // namespace

QString macSandboxProfile(const QString &cwd)
{
    const QString workDir = profileString(resolvedPath(cwd));
    const QString tmpDir = resolvedPath(QDir::tempPath());
    const QString envTmpDir = qEnvironmentVariable("TMPDIR");

    // Unreadable credential locations plus the user-configured deny-read
    // directories (skipped when the working directory is inside one).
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

} // namespace LlamaCpp::Tools
