#pragma once

#include "jmap/sieve/SieveTypes.h"

#include <KLocalizedString>
#include <QString>

namespace javelin::app
{
    // RFC 9661 §2.1 lets a script have no name; it is still shown and selectable.
    [[nodiscard]] inline QString sieveScriptDisplayName(const jmap::sieve::SieveScript& script)
    {
        return script.name.has_value()
                   ? QString::fromStdString(*script.name)
                   : i18nc("@item Sieve script that has no name", "<Unnamed Script>");
    }
} // namespace javelin::app
