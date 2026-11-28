#pragma once

#include <QString>

// Warns (General Messages and the Issues pane) when "Sandbox commands" is
// enabled but the host's sandbox backend is missing (the bash tool would refuse commands).
namespace LlamaCpp::SandboxStatus {

// Empty when the sandbox backend of this host is usable, otherwise why not.
QString unavailableReason();

// Empty when the backend is present, or installable from the Sandbox
// settings page (the MXC runtime download); otherwise why it is missing.
QString backendMissingReason();

// Registers the Issues category and re-checks whenever the setting, the
// startup project or its project settings change.
void setup();

// Re-evaluates and updates the warning; does nothing when unchanged.
void check();

} // namespace LlamaCpp::SandboxStatus
