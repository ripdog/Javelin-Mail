#pragma once

#include "jmap/api/Cancellation.h"
#include "jmap/api/Transport.h"

#include <QCoroTask>

#include <coroutine>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace javelin::jmap::api
{

    // Admits at most a per-endpoint number of concurrent holders, in arrival order. The limit
    // travels with each admission because the server may advertise a new one in a refreshed
    // Session; a lowered limit takes effect as permits are released.
    class EndpointConcurrencyLimiter final
    {
      public:
        class Permit final
        {
          public:
            Permit() = default;
            ~Permit();

            Permit(const Permit&) = delete;
            Permit& operator=(const Permit&) = delete;
            Permit(Permit&& other) noexcept;
            Permit& operator=(Permit&& other) noexcept;

          private:
            friend class EndpointConcurrencyLimiter;

            Permit(EndpointConcurrencyLimiter& limiter, std::string endpoint);
            void release() noexcept;

            EndpointConcurrencyLimiter* m_limiter = nullptr;
            std::string m_endpoint;
        };

        EndpointConcurrencyLimiter() = default;
        EndpointConcurrencyLimiter(const EndpointConcurrencyLimiter&) = delete;
        EndpointConcurrencyLimiter& operator=(const EndpointConcurrencyLimiter&) = delete;
        EndpointConcurrencyLimiter(EndpointConcurrencyLimiter&&) = delete;
        EndpointConcurrencyLimiter& operator=(EndpointConcurrencyLimiter&&) = delete;

        // Resolves with a permit once fewer than the limit are held for the endpoint, or with
        // no permit when cancellation is requested first.
        [[nodiscard]] QCoro::Task<std::optional<Permit>> acquire(EndpointConcurrency concurrency,
                                                                 CancellationToken cancellation);

        [[nodiscard]] std::uint64_t heldPermits(std::string_view endpoint) const;
        [[nodiscard]] std::size_t waitingAdmissions(std::string_view endpoint) const;

      private:
        struct Waiter
        {
            std::uint64_t id = 0;
            std::uint64_t limit = 1;
            std::coroutine_handle<> handle;
            bool suspended = false;
            bool granted = false;
        };

        struct EndpointState
        {
            std::uint64_t held = 0;
            std::deque<Waiter*> waiters;
        };

        class Admission;

        void release(const std::string& endpoint) noexcept;
        void cancelWaiter(const std::string& endpoint, std::uint64_t waiterId);
        void grantWaiting(const std::string& endpoint) noexcept;

        std::unordered_map<std::string, EndpointState> m_endpoints;
        std::uint64_t m_nextWaiterId = 1;
    };

    // Enforces HttpRequest::concurrency for every request sent through it, so that one instance
    // in front of the network transport bounds all work for an endpoint across services.
    class ConcurrencyLimitedTransport final : public AbstractTransport
    {
      public:
        explicit ConcurrencyLimitedTransport(AbstractTransport& transport);

        void invalidateConnections(std::string_view accountId) override;

        [[nodiscard]] QCoro::Task<TransportResult> send(HttpRequest request) override;
        [[nodiscard]] QCoro::Task<TransportResult> sendFromFile(HttpRequest request,
                                                                QString filePath) override;
        [[nodiscard]] QCoro::Task<TransportResult>
        sendFromDevice(HttpRequest request, QIODevice& device,
                       std::uint64_t contentLength) override;
        [[nodiscard]] QCoro::Task<FileTransportResult> sendToFile(HttpRequest request,
                                                                  QString filePath) override;

        [[nodiscard]] const EndpointConcurrencyLimiter& limiter() const;

      private:
        [[nodiscard]] QCoro::Task<std::optional<EndpointConcurrencyLimiter::Permit>>
        admit(std::optional<EndpointConcurrency> concurrency, CancellationToken cancellation);

        AbstractTransport& m_transport;
        EndpointConcurrencyLimiter m_limiter;
    };

} // namespace javelin::jmap::api
