#include "storage/migrations/DefaultMigrationSteps.h"

namespace javelin::jmap::cache
{
    MigrationRunner createDefaultMigrationRunner()
    {
        // Schema changes after the baseline are appended here as ordinary steps.
        return MigrationRunner{{migrations::baselineStep()}};
    }
} // namespace javelin::jmap::cache
