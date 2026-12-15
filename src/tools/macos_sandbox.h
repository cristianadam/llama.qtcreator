// macOS sandbox backend for the chat tools, built on sandbox-exec (Seatbelt):
// default-allow plus a deny list (writes, credential reads, network).
#pragma once

#include <QString>

namespace LlamaCpp::Tools {

/// The Seatbelt profile confining a process in \a cwd (cwd and temp
/// writable, credentials unreadable, no network by default).
QString macSandboxProfile(const QString &cwd);

} // namespace LlamaCpp::Tools
