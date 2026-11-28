// Test stub: the sandbox availability warning needs the real ProjectManager
// and TaskHub. The reasons are test-settable globals for the widget tests.
#include "../src/sandboxstatus.h"

namespace LlamaCpp::SandboxStatus {

namespace Test {
QString unavailableReason;
QString backendMissingReason;
} // namespace Test

QString unavailableReason()
{
    return Test::unavailableReason;
}

QString backendMissingReason()
{
    return Test::backendMissingReason;
}

void setup() {}

void check() {}

} // namespace LlamaCpp::SandboxStatus
