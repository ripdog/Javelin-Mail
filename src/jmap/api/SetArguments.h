#pragma once

#include <glaze/glaze.hpp>

#include <string_view>

namespace javelin::jmap::api
{
    /// `glz::meta` base for /set requests. RFC 8620 §5.3 types `create`, `update`, and `destroy`
    /// as nullable and §3.5 makes null their default, so an empty one is omitted rather than sent
    /// as `{}` or `[]`; RFC 8621 §7.5 `onSuccessUpdateEmail` is the same. Every other argument,
    /// including a false Boolean, is written as given.
    struct OmitEmptySetArguments
    {
        template <class Value>
        static constexpr bool skip_if(Value&& value, const std::string_view key,
                                      const glz::meta_context&)
        {
            if constexpr (requires { value.empty(); })
                return value.empty() && (key == "create" || key == "update" || key == "destroy" ||
                                         key == "onSuccessUpdateEmail");
            else
                return false;
        }
    };
} // namespace javelin::jmap::api
