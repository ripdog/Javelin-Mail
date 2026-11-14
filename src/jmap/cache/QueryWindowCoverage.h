#pragma once

namespace javelin::jmap::cache
{

    enum class QueryWindowCoverage
    {
        Server,
        LocallyProjected,
        Stale,
    };

    enum class QueryWindowMaterialization
    {
        Complete,
        Partial,
    };

    // Where a window's ids came from. A server query window holds the server-ordered ids of its
    // query state, so Email/queryChanges can rebase it exactly. An offline mirror window is listed
    // from the complete local mirror (including pending projections) in local order; it pages
    // the mirror authoritatively but is never a base for Email/queryChanges.
    enum class QueryWindowOrigin
    {
        ServerQuery,
        OfflineMirror,
    };

    [[nodiscard]] constexpr bool isDisplayCurrent(const QueryWindowCoverage coverage,
                                                  const QueryWindowMaterialization materialization)
    {
        return coverage != QueryWindowCoverage::Stale &&
               materialization == QueryWindowMaterialization::Complete;
    }

    [[nodiscard]] constexpr bool
    isPaginationAuthoritative(const QueryWindowCoverage coverage,
                              const QueryWindowMaterialization materialization)
    {
        return coverage == QueryWindowCoverage::Server &&
               materialization == QueryWindowMaterialization::Complete;
    }

} // namespace javelin::jmap::cache
