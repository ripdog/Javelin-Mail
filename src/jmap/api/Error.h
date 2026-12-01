#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace javelin::jmap::api
{

    template <typename T> struct ParsedEnvelope;

    enum class TransportErrorCode
    {
        Cancelled,
        NetworkFailure,
        HttpFailure,
        LocalIoFailure,
        ResponseDecodingFailed,
    };

    // RFC 8620 §3.6.1: a request-level error is an RFC 7807 problem details object.
    struct ProblemDetails
    {
        std::string type;
        std::optional<std::string> limit = std::nullopt;
        std::optional<std::string> detail = std::nullopt;
    };

    inline constexpr std::string_view jmapRequestErrorPrefix = "urn:ietf:params:jmap:error:";

    struct TransportError
    {
        TransportErrorCode code;
        std::string message;
        std::optional<int> httpStatus = std::nullopt;
        std::optional<int> networkError = std::nullopt;
        std::optional<std::chrono::seconds> retryAfter = std::nullopt;
        std::optional<ProblemDetails> problem = std::nullopt;
    };

    // The JMAP request-level error type without its URN prefix, such as "limit".
    [[nodiscard]] constexpr std::optional<std::string_view>
    jmapRequestErrorType(const TransportError& error)
    {
        if (!error.problem.has_value() || !error.problem->type.starts_with(jmapRequestErrorPrefix))
            return std::nullopt;
        return std::string_view{error.problem->type}.substr(jmapRequestErrorPrefix.size());
    }

    enum class AuthErrorCode
    {
        MissingAccessToken,
        MissingRefreshToken,
        TokenExpired,
        TokenRefreshFailed,
        SecretStoreFailure,
    };

    struct AuthError
    {
        AuthErrorCode code;
        std::string message;
    };

    enum class ProtocolErrorCode
    {
        InvalidRequest,
        InvalidResponse,
        CapabilityNegotiationFailed,
        UnsupportedFeature,
    };

    struct ProtocolError
    {
        ProtocolErrorCode code;
        std::string message;
    };

    struct MethodError
    {
        std::string type;
        std::optional<std::string> description = std::nullopt;
    };

    // RFC 8620 §3.6.2: a method error leaves the server's externally visible state unchanged,
    // except serverPartialFail, after which the client must resynchronise the affected data.
    [[nodiscard]] constexpr bool methodErrorLeftStateUnchanged(const std::string_view type)
    {
        return type != "serverPartialFail";
    }

    // RFC 8620 §3.6.2: serverUnavailable is temporary; the same request may succeed later.
    [[nodiscard]] constexpr bool methodErrorIsRetryable(const std::string_view type)
    {
        return type == "serverUnavailable";
    }

    [[nodiscard]] std::string_view toString(TransportErrorCode code);
    [[nodiscard]] std::string_view toString(AuthErrorCode code);
    [[nodiscard]] std::string_view toString(ProtocolErrorCode code);
    [[nodiscard]] ParsedEnvelope<MethodError> parseMethodError(std::string_view json);

} // namespace javelin::jmap::api
