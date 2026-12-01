#include "jmap/api/ConcurrencyLimitedTransport.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace javelin::jmap::api
{
    namespace
    {
        [[nodiscard]] TransportError cancelledWhileQueued()
        {
            return TransportError{
                .code = TransportErrorCode::Cancelled,
                .message = "HTTP request cancelled while waiting for a concurrency slot",
            };
        }
    } // namespace

    EndpointConcurrencyLimiter::Permit::Permit(EndpointConcurrencyLimiter& limiter,
                                               std::string endpoint)
        : m_limiter(&limiter), m_endpoint(std::move(endpoint))
    {
    }

    EndpointConcurrencyLimiter::Permit::~Permit()
    {
        release();
    }

    EndpointConcurrencyLimiter::Permit::Permit(Permit&& other) noexcept
        : m_limiter(std::exchange(other.m_limiter, nullptr)),
          m_endpoint(std::move(other.m_endpoint))
    {
    }

    EndpointConcurrencyLimiter::Permit&
    EndpointConcurrencyLimiter::Permit::operator=(Permit&& other) noexcept
    {
        if (this == &other)
            return *this;
        release();
        m_limiter = std::exchange(other.m_limiter, nullptr);
        m_endpoint = std::move(other.m_endpoint);
        return *this;
    }

    void EndpointConcurrencyLimiter::Permit::release() noexcept
    {
        if (auto* limiter = std::exchange(m_limiter, nullptr))
            limiter->release(m_endpoint);
    }

    class EndpointConcurrencyLimiter::Admission final
    {
      public:
        Admission(EndpointConcurrencyLimiter& limiter, std::string endpoint,
                  const std::uint64_t limit, CancellationToken cancellation)
            : m_limiter(limiter), m_endpoint(std::move(endpoint)),
              m_cancellation(std::move(cancellation))
        {
            m_waiter.limit = limit;
        }

        ~Admission()
        {
            m_registration.reset();
            if (!m_queued)
                return;
            // The awaiting coroutine was destroyed before it resumed. A slot already granted to
            // it is returned; otherwise it leaves the queue, and the waiters it may have been
            // holding back at the head are admitted.
            if (m_waiter.granted)
            {
                m_limiter.release(m_endpoint);
                return;
            }
            const auto state = m_limiter.m_endpoints.find(m_endpoint);
            if (state != m_limiter.m_endpoints.end())
                std::erase(state->second.waiters, &m_waiter);
            m_limiter.grantWaiting(m_endpoint);
        }

        Admission(const Admission&) = delete;
        Admission& operator=(const Admission&) = delete;
        Admission(Admission&&) = delete;
        Admission& operator=(Admission&&) = delete;

        [[nodiscard]] bool await_ready() const noexcept
        {
            return false;
        }

        bool await_suspend(const std::coroutine_handle<> handle)
        {
            m_waiter.id = m_limiter.m_nextWaiterId++;
            m_waiter.handle = handle;
            m_limiter.m_endpoints[m_endpoint].waiters.push_back(&m_waiter);
            m_queued = true;
            m_registration = m_cancellation.registerCallback(
                [limiter = &m_limiter, endpoint = m_endpoint, waiterId = m_waiter.id]
                { limiter->cancelWaiter(endpoint, waiterId); });
            if (!isQueued())
                return false;
            m_waiter.suspended = true;
            return true;
        }

        [[nodiscard]] bool await_resume()
        {
            m_registration.reset();
            m_queued = false;
            return m_waiter.granted;
        }

      private:
        [[nodiscard]] bool isQueued() const
        {
            const auto state = m_limiter.m_endpoints.find(m_endpoint);
            return state != m_limiter.m_endpoints.end() &&
                   std::ranges::find(state->second.waiters, &m_waiter) !=
                       state->second.waiters.end();
        }

        EndpointConcurrencyLimiter& m_limiter;
        std::string m_endpoint;
        CancellationToken m_cancellation;
        CancellationRegistration m_registration;
        Waiter m_waiter;
        bool m_queued = false;
    };

    QCoro::Task<std::optional<EndpointConcurrencyLimiter::Permit>>
    EndpointConcurrencyLimiter::acquire(EndpointConcurrency concurrency,
                                        CancellationToken cancellation)
    {
        if (cancellation.isCancellationRequested())
            co_return std::nullopt;
        const auto limit = std::max<std::uint64_t>(concurrency.limit, 1);
        {
            auto& state = m_endpoints[concurrency.endpoint];
            if (state.waiters.empty() && state.held < limit)
            {
                ++state.held;
                co_return Permit{*this, std::move(concurrency.endpoint)};
            }
        }
        const bool granted =
            co_await Admission{*this, concurrency.endpoint, limit, std::move(cancellation)};
        if (!granted)
            co_return std::nullopt;
        co_return Permit{*this, std::move(concurrency.endpoint)};
    }

    std::uint64_t EndpointConcurrencyLimiter::heldPermits(const std::string_view endpoint) const
    {
        const auto state = m_endpoints.find(std::string{endpoint});
        return state == m_endpoints.end() ? 0 : state->second.held;
    }

    std::size_t EndpointConcurrencyLimiter::waitingAdmissions(const std::string_view endpoint) const
    {
        const auto state = m_endpoints.find(std::string{endpoint});
        return state == m_endpoints.end() ? 0 : state->second.waiters.size();
    }

    void EndpointConcurrencyLimiter::release(const std::string& endpoint) noexcept
    {
        const auto state = m_endpoints.find(endpoint);
        if (state != m_endpoints.end() && state->second.held > 0)
            --state->second.held;
        grantWaiting(endpoint);
    }

    void EndpointConcurrencyLimiter::cancelWaiter(const std::string& endpoint,
                                                  const std::uint64_t waiterId)
    {
        const auto state = m_endpoints.find(endpoint);
        if (state == m_endpoints.end())
            return;
        auto& waiters = state->second.waiters;
        const auto waiter = std::ranges::find_if(waiters, [waiterId](const Waiter* queued)
                                                 { return queued->id == waiterId; });
        if (waiter == waiters.end())
            return;
        const auto handle = (*waiter)->suspended ? (*waiter)->handle : std::coroutine_handle<>{};
        waiters.erase(waiter);
        // A waiter with a lower limit may have been holding back the ones behind it.
        grantWaiting(endpoint);
        if (handle)
            handle.resume();
    }

    void EndpointConcurrencyLimiter::grantWaiting(const std::string& endpoint) noexcept
    {
        const auto found = m_endpoints.find(endpoint);
        if (found == m_endpoints.end())
            return;
        auto& state = found->second;
        std::vector<std::coroutine_handle<>> resumptions;
        while (!state.waiters.empty() && state.held < state.waiters.front()->limit)
        {
            auto* waiter = state.waiters.front();
            state.waiters.pop_front();
            ++state.held;
            waiter->granted = true;
            if (waiter->suspended)
                resumptions.push_back(waiter->handle);
        }
        if (state.held == 0 && state.waiters.empty())
            m_endpoints.erase(found);
        // Resuming may release or acquire again, so the state is not touched afterwards.
        for (const auto handle : resumptions)
            handle.resume();
    }

    ConcurrencyLimitedTransport::ConcurrencyLimitedTransport(AbstractTransport& transport)
        : m_transport(transport)
    {
    }

    void ConcurrencyLimitedTransport::invalidateConnections(const std::string_view accountId)
    {
        m_transport.invalidateConnections(accountId);
    }

    const EndpointConcurrencyLimiter& ConcurrencyLimitedTransport::limiter() const
    {
        return m_limiter;
    }

    QCoro::Task<std::optional<EndpointConcurrencyLimiter::Permit>>
    ConcurrencyLimitedTransport::admit(std::optional<EndpointConcurrency> concurrency,
                                       CancellationToken cancellation)
    {
        if (!concurrency.has_value())
            co_return EndpointConcurrencyLimiter::Permit{};
        co_return co_await m_limiter.acquire(std::move(*concurrency), std::move(cancellation));
    }

    QCoro::Task<TransportResult> ConcurrencyLimitedTransport::send(HttpRequest request)
    {
        const auto permit = co_await admit(request.concurrency, request.cancellation);
        if (!permit.has_value())
            co_return cancelledWhileQueued();
        co_return co_await m_transport.send(std::move(request));
    }

    QCoro::Task<TransportResult> ConcurrencyLimitedTransport::sendFromFile(HttpRequest request,
                                                                           QString filePath)
    {
        const auto permit = co_await admit(request.concurrency, request.cancellation);
        if (!permit.has_value())
            co_return cancelledWhileQueued();
        co_return co_await m_transport.sendFromFile(std::move(request), std::move(filePath));
    }

    QCoro::Task<TransportResult>
    ConcurrencyLimitedTransport::sendFromDevice(HttpRequest request, QIODevice& device,
                                                const std::uint64_t contentLength)
    {
        const auto permit = co_await admit(request.concurrency, request.cancellation);
        if (!permit.has_value())
            co_return cancelledWhileQueued();
        co_return co_await m_transport.sendFromDevice(std::move(request), device, contentLength);
    }

    QCoro::Task<FileTransportResult> ConcurrencyLimitedTransport::sendToFile(HttpRequest request,
                                                                             QString filePath)
    {
        const auto permit = co_await admit(request.concurrency, request.cancellation);
        if (!permit.has_value())
            co_return cancelledWhileQueued();
        co_return co_await m_transport.sendToFile(std::move(request), std::move(filePath));
    }

} // namespace javelin::jmap::api
