#pragma once

#include "protocol/BoundaryEventContract.h"
#include "protocol/DaemonRequestHandler.h"
#include "protocol/ProtocolValidation.h"
#include "protocol/SocketFrameCodec.h"
#include "protocol/SocketSecurity.h"

#include <QByteArray>

#include <optional>
#include <variant>

class QLocalServer;
class QLocalSocket;

namespace javelin::protocol::detail
{
    struct EncodedPayload
    {
        SocketFrameKind kind = SocketFrameKind::ProtocolError;
        QByteArray payload;
    };

    using EncodedPayloadResult = std::variant<EncodedPayload, SocketFrameError>;

    struct DecodedActivationRequest
    {
        ProtocolVersion protocol;
        BuildIdentity build;
        /// The route follows the frozen header and is decoded only after the peer's protocol and
        /// build are known to be compatible.
        QByteArray routePayload;
    };

    [[nodiscard]] EncodedPayloadResult encodeClientRequest(const ClientRequest& request);
    [[nodiscard]] std::variant<ClientRequest, SocketFrameError>
    decodeClientRequest(SocketFrameKind kind, const QByteArray& payload);

    [[nodiscard]] EncodedPayloadResult encodeHandshakeReply(const HandshakeReply& reply);
    [[nodiscard]] EncodedPayloadResult encodeCommandReply(const CommandReply& reply);
    [[nodiscard]] EncodedPayloadResult
    encodeMaterializationReply(const MaterializationReply& reply);
    [[nodiscard]] EncodedPayloadResult encodeSettingsReadReply(const SettingsReadReply& reply);
    [[nodiscard]] EncodedPayloadResult encodeSettingsUpdateReply(const SettingsUpdateReply& reply);
    [[nodiscard]] EncodedPayloadResult
    encodeOptionalError(SocketFrameKind kind, const std::optional<BoundaryError>& error);

    [[nodiscard]] std::variant<HandshakeReply, SocketFrameError>
    decodeHandshakeReply(const QByteArray& payload);
    [[nodiscard]] std::variant<CommandReply, SocketFrameError>
    decodeCommandReply(const QByteArray& payload);
    [[nodiscard]] std::variant<MaterializationReply, SocketFrameError>
    decodeMaterializationReply(const QByteArray& payload);
    [[nodiscard]] std::variant<SettingsReadReply, SocketFrameError>
    decodeSettingsReadReply(const QByteArray& payload);
    [[nodiscard]] std::variant<SettingsUpdateReply, SocketFrameError>
    decodeSettingsUpdateReply(const QByteArray& payload);
    [[nodiscard]] std::variant<std::optional<BoundaryError>, SocketFrameError>
    decodeOptionalError(const QByteArray& payload);

    [[nodiscard]] EncodedPayloadResult encodeActivationRequest(const SocketEndpointOptions& options,
                                                               const ActivationRoute& route);
    [[nodiscard]] std::variant<DecodedActivationRequest, SocketFrameError>
    decodeActivationRequest(const QByteArray& payload);
    [[nodiscard]] EncodedPayloadResult encodeBoundaryEvent(const BoundaryEvent& event);
    [[nodiscard]] std::variant<BoundaryEvent, SocketFrameError>
    decodeBoundaryEvent(const QByteArray& payload);
    [[nodiscard]] std::variant<SocketFrameError, std::optional<BoundaryError>>
    decodeProtocolError(const QByteArray& payload);
    [[nodiscard]] EncodedPayloadResult encodeProtocolError(const SocketFrameError& error);

    [[nodiscard]] std::optional<SocketTransportError>
    validateRuntimeDirectory(const SocketEndpointOptions& options);
    [[nodiscard]] std::optional<SocketTransportError>
    listenOnLocalServer(QLocalServer& server, const SocketEndpointOptions& options,
                        QString addressInUseDetail);
    void closeLocalServer(QLocalServer* server, const QString& socketPath);
    /// The process id of the connected peer, where the platform reports it.
    [[nodiscard]] std::optional<qint64> peerProcessId(QLocalSocket& socket);
    [[nodiscard]] std::optional<SocketTransportError> validatePeerCredentials(QLocalSocket& socket,
                                                                              bool enforce);
    [[nodiscard]] BoundaryError makeBoundaryError(const SocketTransportError& error);
    [[nodiscard]] bool isReadyReply(const HandshakeReply& reply);
    [[nodiscard]] bool sameEventKind(const std::optional<BoundaryEvent>& left,
                                     const std::optional<BoundaryEvent>& right);
    void mergeInvalidation(CacheInvalidation& target, const CacheInvalidation& source,
                           const BoundaryLimits& limits);
} // namespace javelin::protocol::detail
