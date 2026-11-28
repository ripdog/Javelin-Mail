#pragma once

#include <optional>
#include <string>

namespace javelin::jmap::sieve
{
    struct SieveScript
    {
        std::string id;
        // RFC 9661 §2.1: null when the server gives the script no name.
        std::optional<std::string> name;
        std::string blobId;
        bool isActive = false;
    };
} // namespace javelin::jmap::sieve
