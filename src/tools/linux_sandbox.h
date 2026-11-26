// Linux sandbox backend for the chat tools, built on bubblewrap (bwrap):
// read-only root (cwd and temp writable), fresh pid/ipc/uts namespaces, secrets hidden, no network.
#pragma once

#include <QString>
#include <QStringList>

namespace LlamaCpp::Tools {

/// Result of building the Linux sandbox wrapper.
struct LinuxSandboxSpec
{
    QString program; // bwrap executable; empty when \a error is set
    QStringList arguments; // wrapper arguments; the shell and the command
    // follow them
    QString error; // actionable, non-empty on failure
};

/// The bubblewrap executable: the LLAMA_BWRAP override (the tests point it
/// at a fake bwrap, a developer at a build of their own), then bwrap on the
/// PATH. Empty when there is none.
QString findBwrap();

/// Builds the `bwrap` wrapper confining a command in \a cwd (read-only root,
/// cwd and temp writable, secrets hidden, fresh namespaces, no network by default).
/// First runs a one-shot probe (Ubuntu's AppArmor can refuse the setup); \a error is set on failure.
LinuxSandboxSpec linuxSandboxSpec(const QString &cwd);

} // namespace LlamaCpp::Tools
