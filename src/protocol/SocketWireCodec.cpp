#include "protocol/SocketWireCodecInternal.h"

#include "protocol/WireCodec.h"

#include <QBuffer>
#include <QDataStream>

#include <algorithm>
#include <type_traits>
#include <utility>

namespace javelin::protocol
{
    namespace
    {
        using detail::EncodedPayload;
        using detail::EncodedPayloadResult;

        [[nodiscard]] SocketFrameError malformed(QString detail)
        {
            return {.code = SocketFrameErrorCode::MalformedPayload, .detail = std::move(detail)};
        }

        // Messages exchanged before build compatibility is known use a frozen byte layout, so a
        // peer from another build can still read the handshake and receive a typed
        // incompatibility instead of a decoding failure. Never change these layouts. Every message
        // after a successful handshake uses the generic wire codec, because both peers are then
        // known to be the same build.

        // Builds before exact build identity sent a two-part protocol version in this slot and
        // rejected a HELLO whose first part differed. The slot keeps one fixed value so those
        // builds still decode the handshake and answer with a typed rejection; nothing compares
        // it any more.
        struct LayoutMarker
        {
            static constexpr quint16 major = 6;
            static constexpr quint16 minor = 0;
        };
        class FrozenWriter final
        {
          public:
            FrozenWriter() : m_stream(&m_payload, QIODeviceBase::WriteOnly)
            {
                m_stream.setVersion(QDataStream::Qt_6_6);
                m_stream.setByteOrder(QDataStream::BigEndian);
            }

            FrozenWriter& operator<<(LayoutMarker)
            {
                m_stream << LayoutMarker::major << LayoutMarker::minor;
                return *this;
            }

            FrozenWriter& operator<<(const BuildIdentity& build)
            {
                m_stream << build.application << build.revision;
                return *this;
            }

            FrozenWriter& operator<<(const BoundaryError& error)
            {
                m_stream << static_cast<quint8>(error.code) << error.field << error.detail;
                return *this;
            }

            template <typename Value> FrozenWriter& operator<<(const Value& value)
            {
                m_stream << value;
                return *this;
            }

            [[nodiscard]] EncodedPayloadResult finish(const SocketFrameKind kind)
            {
                if (m_stream.status() != QDataStream::Ok)
                    return malformed(QStringLiteral("could not encode the protocol payload"));
                return EncodedPayload{.kind = kind, .payload = std::move(m_payload)};
            }

          private:
            QByteArray m_payload;
            QDataStream m_stream;
        };

        class FrozenReader final
        {
          public:
            explicit FrozenReader(const QByteArray& payload) : m_buffer(&m_payload)
            {
                m_payload = payload;
                m_buffer.open(QIODeviceBase::ReadOnly);
                m_stream.setDevice(&m_buffer);
                m_stream.setVersion(QDataStream::Qt_6_6);
                m_stream.setByteOrder(QDataStream::BigEndian);
            }

            FrozenReader& operator>>(LayoutMarker)
            {
                quint16 ignoredMajor = 0;
                quint16 ignoredMinor = 0;
                m_stream >> ignoredMajor >> ignoredMinor;
                return *this;
            }

            FrozenReader& operator>>(BuildIdentity& build)
            {
                m_stream >> build.application >> build.revision;
                return *this;
            }

            FrozenReader& operator>>(BoundaryError& error)
            {
                quint8 code = 0;
                m_stream >> code >> error.field >> error.detail;
                if (code > static_cast<quint8>(BoundaryErrorCode::ProtocolViolation))
                    m_stream.setStatus(QDataStream::ReadCorruptData);
                error.code = static_cast<BoundaryErrorCode>(code);
                return *this;
            }

            FrozenReader& operator>>(bool& value)
            {
                quint8 encoded = 0;
                m_stream >> encoded;
                if (encoded > 1)
                    m_stream.setStatus(QDataStream::ReadCorruptData);
                value = encoded != 0;
                return *this;
            }

            template <typename Value> FrozenReader& operator>>(Value& value)
            {
                m_stream >> value;
                return *this;
            }

            [[nodiscard]] bool ok() const
            {
                return m_stream.status() == QDataStream::Ok;
            }

            /// Bytes after the frozen header, which are encoded with the generic wire codec.
            [[nodiscard]] QByteArray remainder() const
            {
                return m_payload.mid(m_buffer.pos());
            }

            [[nodiscard]] bool atEnd() const
            {
                return ok() && m_stream.atEnd();
            }

          private:
            QByteArray m_payload;
            QBuffer m_buffer;
            QDataStream m_stream;
        };

        template <typename Value>
        [[nodiscard]] std::variant<QByteArray, SocketFrameError> encodeValue(const Value& value)
        {
            auto encoded = wire::encode(value);
            if (const auto* error = std::get_if<wire::CodecError>(&encoded))
                return malformed(error->message);
            return std::get<QByteArray>(std::move(encoded));
        }

        template <typename Value>
        [[nodiscard]] EncodedPayloadResult encodePayload(const SocketFrameKind kind,
                                                         const Value& value)
        {
            auto encoded = encodeValue(value);
            if (const auto* error = std::get_if<SocketFrameError>(&encoded))
                return *error;
            return EncodedPayload{.kind = kind,
                                  .payload = std::get<QByteArray>(std::move(encoded))};
        }

        template <typename Value>
        [[nodiscard]] std::variant<Value, SocketFrameError> decodePayload(const QByteArray& payload)
        {
            auto decoded = wire::decodeValue<Value>(payload);
            if (const auto* error = std::get_if<wire::CodecError>(&decoded))
                return malformed(error->message);
            return std::get<Value>(std::move(decoded));
        }

        /// Client request frame kinds follow the ClientRequest alternatives in order.
        constexpr auto firstClientRequestKind =
            static_cast<std::uint16_t>(SocketFrameKind::HelloRequest);
        static_assert(static_cast<std::uint16_t>(SocketFrameKind::PingRequest) -
                          firstClientRequestKind + 1 ==
                      std::variant_size_v<ClientRequest>);
        static_assert(std::is_same_v<std::variant_alternative_t<0, ClientRequest>, HelloRequest>);
        static_assert(std::is_same_v<std::variant_alternative_t<7, ClientRequest>, PingRequest>);

        template <std::size_t Index = 0>
        [[nodiscard]] std::variant<ClientRequest, SocketFrameError>
        decodeClientRequestAlternative(const std::size_t index, const QByteArray& payload)
        {
            if constexpr (Index == std::variant_size_v<ClientRequest>)
            {
                return malformed(QStringLiteral("frame is not a client request"));
            }
            else
            {
                if (index != Index)
                    return decodeClientRequestAlternative<Index + 1>(index, payload);
                using Request = std::variant_alternative_t<Index, ClientRequest>;
                auto decoded = decodePayload<Request>(payload);
                if (auto* error = std::get_if<SocketFrameError>(&decoded))
                    return std::move(*error);
                return ClientRequest{std::get<Request>(std::move(decoded))};
            }
        }
    } // namespace

    namespace detail
    {
        EncodedPayloadResult encodeClientRequest(const ClientRequest& request)
        {
            const auto kind =
                static_cast<SocketFrameKind>(firstClientRequestKind + request.index());
            if (const auto* hello = std::get_if<HelloRequest>(&request))
                return (FrozenWriter{} << LayoutMarker{} << hello->build).finish(kind);
            return std::visit([kind](const auto& value) { return encodePayload(kind, value); },
                              request);
        }

        std::variant<ClientRequest, SocketFrameError>
        decodeClientRequest(const SocketFrameKind kind, const QByteArray& payload)
        {
            const auto raw = static_cast<std::uint16_t>(kind);
            if (raw < firstClientRequestKind ||
                raw >= firstClientRequestKind + std::variant_size_v<ClientRequest>)
                return malformed(QStringLiteral("frame is not a client request"));
            if (kind == SocketFrameKind::HelloRequest)
            {
                HelloRequest request;
                FrozenReader reader{payload};
                reader >> LayoutMarker{} >> request.build;
                if (!reader.atEnd())
                    return malformed(QStringLiteral("invalid HELLO payload"));
                return ClientRequest{std::move(request)};
            }
            return decodeClientRequestAlternative(raw - firstClientRequestKind, payload);
        }

        EncodedPayloadResult encodeHandshakeReply(const HandshakeReply& reply)
        {
            FrozenWriter writer;
            if (const auto* ready = std::get_if<ReadyReply>(&reply))
                writer << quint8{0} << LayoutMarker{} << ready->daemon.value
                       << ready->cache.instance.value << ready->cache.schema.value
                       << quint64{ready->cache.dataVersion.value} << ready->cacheDatabasePath
                       << quint64{ready->epoch.value} << quint64{ready->settingsRevision.value};
            else
                writer << quint8{1} << std::get<HandshakeRejected>(reply).error;
            return writer.finish(SocketFrameKind::HelloReply);
        }

        std::variant<HandshakeReply, SocketFrameError>
        decodeHandshakeReply(const QByteArray& payload)
        {
            FrozenReader reader{payload};
            quint8 kind = 0;
            reader >> kind;
            if (kind == 0)
            {
                ReadyReply ready;
                quint64 dataVersion = 0;
                quint64 epoch = 0;
                quint64 settingsRevision = 0;
                reader >> LayoutMarker{} >> ready.daemon.value >> ready.cache.instance.value >>
                    ready.cache.schema.value >> dataVersion >> ready.cacheDatabasePath >> epoch >>
                    settingsRevision;
                if (!reader.atEnd())
                    return malformed(QStringLiteral("invalid READY reply"));
                ready.cache.dataVersion.value = dataVersion;
                ready.epoch.value = epoch;
                ready.settingsRevision.value = settingsRevision;
                return HandshakeReply{std::move(ready)};
            }
            HandshakeRejected rejected;
            reader >> rejected.error;
            if (kind != 1 || !reader.atEnd())
                return malformed(QStringLiteral("invalid handshake reply"));
            return HandshakeReply{std::move(rejected)};
        }

        EncodedPayloadResult encodeCommandReply(const CommandReply& reply)
        {
            return encodePayload(SocketFrameKind::CommandReplyFrame, reply);
        }

        EncodedPayloadResult encodeMaterializationReply(const MaterializationReply& reply)
        {
            return encodePayload(SocketFrameKind::MaterializationReplyFrame, reply);
        }

        EncodedPayloadResult encodeSettingsReadReply(const SettingsReadReply& reply)
        {
            return encodePayload(SocketFrameKind::SettingsReadReplyFrame, reply);
        }

        EncodedPayloadResult encodeSettingsUpdateReply(const SettingsUpdateReply& reply)
        {
            return encodePayload(SocketFrameKind::SettingsUpdateReplyFrame, reply);
        }

        EncodedPayloadResult encodeOptionalError(const SocketFrameKind kind,
                                                 const std::optional<BoundaryError>& error)
        {
            return encodePayload(kind, error);
        }

        std::variant<CommandReply, SocketFrameError> decodeCommandReply(const QByteArray& payload)
        {
            return decodePayload<CommandReply>(payload);
        }

        std::variant<MaterializationReply, SocketFrameError>
        decodeMaterializationReply(const QByteArray& payload)
        {
            return decodePayload<MaterializationReply>(payload);
        }

        std::variant<SettingsReadReply, SocketFrameError>
        decodeSettingsReadReply(const QByteArray& payload)
        {
            return decodePayload<SettingsReadReply>(payload);
        }

        std::variant<SettingsUpdateReply, SocketFrameError>
        decodeSettingsUpdateReply(const QByteArray& payload)
        {
            return decodePayload<SettingsUpdateReply>(payload);
        }

        std::variant<std::optional<BoundaryError>, SocketFrameError>
        decodeOptionalError(const QByteArray& payload)
        {
            return decodePayload<std::optional<BoundaryError>>(payload);
        }

        EncodedPayloadResult encodeActivationRequest(const SocketEndpointOptions& options,
                                                     const ActivationRoute& route)
        {
            auto encodedRoute = encodeActivationRoute(route);
            if (const auto* error = std::get_if<SocketFrameError>(&encodedRoute))
                return *error;
            auto header = (FrozenWriter{} << LayoutMarker{}
                                          << options.expectedBuild.value_or(BuildIdentity{}))
                              .finish(SocketFrameKind::ActivationRequest);
            if (auto* payload = std::get_if<EncodedPayload>(&header))
                payload->payload.append(std::get<QByteArray>(encodedRoute));
            return header;
        }

        std::variant<DecodedActivationRequest, SocketFrameError>
        decodeActivationRequest(const QByteArray& payload)
        {
            DecodedActivationRequest request;
            FrozenReader reader{payload};
            reader >> LayoutMarker{} >> request.build;
            if (!reader.ok())
                return malformed(QStringLiteral("invalid activation request"));
            request.routePayload = reader.remainder();
            return request;
        }

        EncodedPayloadResult encodeBoundaryEvent(const BoundaryEvent& event)
        {
            return encodePayload(SocketFrameKind::BoundaryEventFrame, event);
        }

        std::variant<BoundaryEvent, SocketFrameError> decodeBoundaryEvent(const QByteArray& payload)
        {
            return decodePayload<BoundaryEvent>(payload);
        }

        std::variant<SocketFrameError, std::optional<BoundaryError>>
        decodeProtocolError(const QByteArray& payload)
        {
            FrozenReader reader{payload};
            quint8 code = 0;
            QString detail;
            reader >> code >> detail;
            if (!reader.atEnd() ||
                code > static_cast<quint8>(SocketFrameErrorCode::MalformedPayload))
                return malformed(QStringLiteral("invalid protocol error"));
            return std::optional<BoundaryError>{BoundaryError{
                .code = BoundaryErrorCode::ProtocolViolation,
                .field = QStringLiteral("socket"),
                .detail = detail,
            }};
        }

        EncodedPayloadResult encodeProtocolError(const SocketFrameError& error)
        {
            return (FrozenWriter{} << static_cast<quint8>(error.code) << error.detail)
                .finish(SocketFrameKind::ProtocolError);
        }

        BoundaryError makeBoundaryError(const SocketTransportError& error)
        {
            auto code = BoundaryErrorCode::TransportUnavailable;
            if (error.reason == SocketDisconnectReason::ProtocolViolation)
                code = BoundaryErrorCode::ProtocolViolation;
            else if (error.reason == SocketDisconnectReason::QueueOverflow)
                code = BoundaryErrorCode::Busy;
            return {.code = code, .field = QStringLiteral("socket"), .detail = error.detail};
        }

        bool isReadyReply(const HandshakeReply& reply)
        {
            return std::holds_alternative<ReadyReply>(reply);
        }

        bool sameEventKind(const std::optional<BoundaryEvent>& left,
                           const std::optional<BoundaryEvent>& right)
        {
            return left.has_value() && right.has_value() && left->index() == right->index();
        }

        void mergeInvalidation(CacheInvalidation& target, const CacheInvalidation& source,
                               const BoundaryLimits& limits)
        {
            const auto appendUnique = [](auto& values, const auto& value, const std::size_t maximum)
            {
                if (values.size() < maximum && !std::ranges::contains(values, value))
                    values.push_back(value);
            };
            target.epoch = source.epoch;
            target.optimisticProjection =
                target.optimisticProjection || source.optimisticProjection;
            if (target.accountId.isEmpty())
                target.accountId = source.accountId;
            for (const auto domain : source.changedDomains)
                appendUnique(target.changedDomains, domain, limits.maximumCollectionItems);
            for (const auto& key : source.affectedKeys)
                appendUnique(target.affectedKeys, key, limits.maximumAffectedKeys);
            for (const auto& mailboxId : source.mailboxIds)
                appendUnique(target.mailboxIds, mailboxId, limits.maximumAffectedKeys);
            for (const auto& emailId : source.messageContentEmailIds)
                appendUnique(target.messageContentEmailIds, emailId, limits.maximumAffectedKeys);
            for (const auto& window : source.mailboxWindows)
            {
                const auto found =
                    std::ranges::find_if(target.mailboxWindows,
                                         [&window](const MailboxWindowInvalidation& existing)
                                         {
                                             return existing.mailboxId == window.mailboxId &&
                                                    existing.queryKey == window.queryKey &&
                                                    existing.offset == window.offset &&
                                                    existing.limit == window.limit;
                                         });
                if (found == target.mailboxWindows.end())
                {
                    if (target.mailboxWindows.size() < limits.maximumCollectionItems)
                        target.mailboxWindows.push_back(window);
                }
                else if (window.total.has_value())
                {
                    found->total = window.total;
                }
            }
            for (const auto& window : source.searchWindows)
            {
                const auto found =
                    std::ranges::find_if(target.searchWindows,
                                         [&window](const SearchWindowInvalidation& existing)
                                         {
                                             return existing.queryKey == window.queryKey &&
                                                    existing.offset == window.offset &&
                                                    existing.limit == window.limit;
                                         });
                if (found == target.searchWindows.end())
                {
                    if (target.searchWindows.size() < limits.maximumCollectionItems)
                        target.searchWindows.push_back(window);
                }
                else if (window.total.has_value())
                {
                    found->total = window.total;
                }
            }
        }
    } // namespace detail

    std::variant<QByteArray, SocketFrameError> encodeActivationRoute(const ActivationRoute& route)
    {
        return encodeValue(route);
    }

    std::variant<ActivationRoute, SocketFrameError> decodeActivationRoute(const QByteArray& payload)
    {
        return decodePayload<ActivationRoute>(payload);
    }

    std::variant<QByteArray, SocketFrameError>
    encodeActivationReply(const std::optional<BoundaryError>& error)
    {
        FrozenWriter writer;
        writer << error.has_value();
        if (error.has_value())
            writer << *error;
        auto encoded = writer.finish(SocketFrameKind::ActivationReply);
        if (const auto* failure = std::get_if<SocketFrameError>(&encoded))
            return *failure;
        return std::get<EncodedPayload>(std::move(encoded)).payload;
    }

    std::variant<std::optional<BoundaryError>, SocketFrameError>
    decodeActivationReply(const QByteArray& payload)
    {
        FrozenReader reader{payload};
        bool hasError = false;
        reader >> hasError;
        std::optional<BoundaryError> error;
        if (hasError)
            reader >> error.emplace();
        if (!reader.atEnd())
            return malformed(QStringLiteral("invalid activation reply"));
        return error;
    }
} // namespace javelin::protocol
