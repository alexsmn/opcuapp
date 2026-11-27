#include "opcua/session/server_session_manager.h"

#include "opcua/base/boost_log.h"
#include "opcua/transport/binary/crypto.h"
#include "opcua/types/localized_text.h"
#include "opcua/types/status_or.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace opcua {

namespace {

BoostLogger logger_{LOG_NAME("ServerSessionManager")};

Status SessionMissingStatus() {
  return StatusCode::Bad_SessionIdInvalid;
}

// Renders a session's authenticated user id for log tags. Empty before
// activation and for an anonymous session, so sinks drop the attribute.
std::string UserIdTag(const std::optional<AuthenticationResult>& auth) {
  return auth.has_value() ? auth->user_id.ToString() : std::string{};
}

std::span<const std::uint8_t> ByteSpan(const ByteString& v) {
  return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size()};
}

// Verifies the ActivateSession clientSignature: an RSA-PKCS#1-SHA256 signature
// over (serverCertificate || serverNonce) made with the private key of the
// client application instance certificate (OPC UA Part 4 §5.7.3
// ActivateSession,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3).
bool VerifyApplicationSignature(const ByteString& client_certificate_der,
                                const ByteString& server_certificate,
                                const ByteString& server_nonce,
                                const ByteString& signature) {
  auto certificate =
      binary::crypto::LoadDerCertificate(ByteSpan(client_certificate_der));
  if (!certificate.ok()) {
    return false;
  }
  auto public_key = binary::crypto::CertificatePublicKey(*certificate);
  if (!public_key.ok()) {
    return false;
  }
  ByteString data;
  data.reserve(server_certificate.size() + server_nonce.size());
  data.insert(data.end(), server_certificate.begin(), server_certificate.end());
  data.insert(data.end(), server_nonce.begin(), server_nonce.end());
  return binary::crypto::RsaPkcs1Sha256Verify(*public_key, ByteSpan(data),
                                              ByteSpan(signature));
}

// The AsymmetricSignatureAlgorithm URI (RSA-PKCS#1-SHA256) of the RSA
// policies this stack offers, as the client side names it
// (opcua/transport/binary/client_secure_channel.cpp).
constexpr std::string_view kRsaSha256SignatureUri =
    "http://www.w3.org/2001/04/xmldsig-more#rsa-sha256";

// Computes the CreateSession serverSignature: the legacy calculation signs
// (clientCertificate || clientNonce) with the server's private key (OPC UA
// Part 4 §6.1.8 Calculating Signatures used in CreateSession and
// ActivateSession, Table 102,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/6.1.8).
StatusOr<ByteString> SignClientCertificateAndNonce(
    const std::function<StatusOr<ByteString>(std::span<const std::uint8_t>)>&
        sign_with_server_key,
    const ByteString& client_certificate,
    const ByteString& client_nonce) {
  ByteString data;
  data.reserve(client_certificate.size() + client_nonce.size());
  data.insert(data.end(), client_certificate.begin(), client_certificate.end());
  data.insert(data.end(), client_nonce.begin(), client_nonce.end());
  return sign_with_server_key(ByteSpan(data));
}

// Recovers the cleartext password from an encrypted UserNameIdentityToken.
// The decrypted secret is [length(UInt32 LE) || password || serverNonce]; the
// trailing serverNonce must match the session's nonce (OPC UA Part 4
// §7.40.2.2 Legacy Encrypted Token Secret Format,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.40.2.2).
StatusOr<std::string> RecoverEncryptedPassword(
    const std::function<StatusOr<ByteString>(std::span<const std::uint8_t>)>&
        decrypt_user_token,
    const ByteString& ciphertext,
    const ByteString& server_nonce) {
  if (!decrypt_user_token) {
    return StatusOr<std::string>{Status{StatusCode::Bad_IdentityTokenRejected}};
  }
  auto plaintext = decrypt_user_token(ByteSpan(ciphertext));
  if (!plaintext.ok()) {
    return StatusOr<std::string>{Status{StatusCode::Bad_IdentityTokenRejected}};
  }
  if (plaintext->size() < 4) {
    return StatusOr<std::string>{Status{StatusCode::Bad_IdentityTokenRejected}};
  }
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(plaintext->data());
  const std::uint32_t length = static_cast<std::uint32_t>(bytes[0]) |
                               (static_cast<std::uint32_t>(bytes[1]) << 8) |
                               (static_cast<std::uint32_t>(bytes[2]) << 16) |
                               (static_cast<std::uint32_t>(bytes[3]) << 24);
  if (length > plaintext->size() - 4 || length < server_nonce.size()) {
    return StatusOr<std::string>{Status{StatusCode::Bad_IdentityTokenRejected}};
  }
  const std::size_t password_len = length - server_nonce.size();
  const auto secret_begin = plaintext->begin() + 4;
  if (!std::equal(server_nonce.begin(), server_nonce.end(),
                  secret_begin + static_cast<std::ptrdiff_t>(password_len))) {
    return StatusOr<std::string>{Status{StatusCode::Bad_IdentityTokenRejected}};
  }
  return StatusOr<std::string>{std::string{
      secret_begin, secret_begin + static_cast<std::ptrdiff_t>(password_len)}};
}

}  // namespace

ServerSessionManager::ServerSessionManager(
    ServerSessionManagerContext&& context)
    : ServerSessionManagerContext{std::move(context)},
      login_lockout_{lockout, [this] { return Now(); }} {}

Awaitable<CreateSessionResponse> ServerSessionManager::CreateSession(
    CreateSessionRequest request) {
  PruneExpiredSessions();

  // SecureChannel binding: a secured session must present, at the session
  // layer, the same client application instance certificate the SecureChannel
  // already validated (OPC UA Part 4 §5.7.2).
  if (request.channel_secure) {
    if (request.client_certificate.empty() ||
        request.client_certificate != request.channel_certificate) {
      LOG_WARNING(logger_) << "OPC UA session creation rejected"
                           << LOG_TAG("Reason", "ClientCertificateMismatch")
                           << LOG_TAG("Peer", request.peer);
      co_return CreateSessionResponse{
          .status = StatusCode::Bad_ApplicationSignatureInvalid};
    }
  }

  // Session caps. OPC UA Part 4 §5.7.2.3 Service results, Bad_TooManySessions,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2.3
  if (max_sessions != 0 && sessions_.size() >= max_sessions) {
    LOG_WARNING(logger_) << "OPC UA session creation rejected"
                         << LOG_TAG("Reason", "TooManySessions")
                         << LOG_TAG("Peer", request.peer);
    co_return CreateSessionResponse{.status = StatusCode::Bad_TooManySessions};
  }
  if (max_sessions_per_peer != 0) {
    const auto address = PeerAddress(request.peer);
    const auto from_peer = std::ranges::count_if(sessions_, [&](const auto& e) {
      return PeerAddress(e.second.peer) == address;
    });
    if (static_cast<std::size_t>(from_peer) >= max_sessions_per_peer) {
      LOG_WARNING(logger_) << "OPC UA session creation rejected"
                           << LOG_TAG("Reason", "TooManySessionsFromPeer")
                           << LOG_TAG("Peer", request.peer);
      co_return CreateSessionResponse{.status =
                                          StatusCode::Bad_TooManySessions};
    }
  }

  // serverSignature, made before the session exists so a signing failure
  // leaves nothing behind. Not generated under SecurityMode None (OPC UA
  // Part 4 §5.7.2 CreateSession,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2).
  std::string server_signature_algorithm;
  ByteString server_signature;
  if (request.channel_secure && sign_with_server_key) {
    auto signature = SignClientCertificateAndNonce(
        sign_with_server_key, request.client_certificate, request.client_nonce);
    if (!signature.ok()) {
      LOG_WARNING(logger_) << "OPC UA session creation failed"
                           << LOG_TAG("Reason", "ServerSignatureFailed")
                           << LOG_TAG("Peer", request.peer);
      co_return CreateSessionResponse{.status = StatusCode::Bad};
    }
    server_signature_algorithm = std::string{kRsaSha256SignatureUri};
    server_signature = std::move(*signature);
  }

  const auto revised_timeout = ReviseTimeout(request.requested_timeout);
  const auto session_id = MakeSessionId();
  const auto authentication_token = MakeAuthenticationToken();

  SessionState session{
      .session_id = session_id,
      .authentication_token = authentication_token,
      .server_nonce = MakeServerNonce(),
      .client_certificate = request.client_certificate,
      .revised_timeout = revised_timeout,
      // Until the first ActivateSession the session lives only as long as the
      // activation window allows; activation restarts it on revised_timeout.
      .expires_at =
          Now() + (activation_timeout.is_zero()
                       ? revised_timeout
                       : std::min(activation_timeout, revised_timeout)),
      .peer = request.peer,
  };

  auto server_nonce = session.server_nonce;
  sessions_.insert_or_assign(authentication_token, std::move(session));

  LOG_INFO(logger_) << "OPC UA session created"
                    << LOG_TAG("SessionId", session_id.ToString())
                    << LOG_TAG("AuthenticationToken",
                               authentication_token.ToString())
                    << LOG_TAG("RequestedTimeoutMs",
                               request.requested_timeout.InMilliseconds())
                    << LOG_TAG("RevisedTimeoutMs",
                               revised_timeout.InMilliseconds())
                    << LOG_TAG("Peer", request.peer);

  co_return CreateSessionResponse{
      .status = StatusCode::Good,
      .session_id = session_id,
      .authentication_token = authentication_token,
      .server_nonce = std::move(server_nonce),
      .server_certificate = server_certificate,
      .revised_timeout = revised_timeout,
      .server_signature_algorithm = std::move(server_signature_algorithm),
      .server_signature = std::move(server_signature),
  };
}

Awaitable<ActivateSessionResponse> ServerSessionManager::ActivateSession(
    ActivateSessionRequest request) {
  PruneExpiredSessions();

  auto session_it = sessions_.find(request.authentication_token);
  if (session_it == sessions_.end())
    co_return ActivateSessionResponse{SessionMissingStatus()};
  // cppcheck-suppress derefInvalidIteratorRedundantCheck
  auto& session = session_it->second;
  // The session is bound to this ActivateSession solely by the
  // authenticationToken — a secret, random per-session capability carried in
  // the RequestHeader — plus the client application signature verified below
  // (OPC UA Part 4 §5.6.3). The conformant ActivateSessionRequest carries no
  // sessionId; it is not a security boundary (the server returns it in
  // cleartext next to the token in CreateSessionResponse), so it is not
  // consulted here. `request.session_id` may therefore be null for wire
  // requests; use the session's own id for logging and audits.
  const NodeId session_id = session.session_id;
  auto lockout_keys = LockoutKeys(request.peer, session.client_certificate);

  // A client locked out by repeated identity-token failures is refused before
  // anything is evaluated, its own certificate signature included (OPC UA Part
  // 4 §7.40.2.1,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.40.2.1).
  if (login_lockout_.IsLockedOut(lockout_keys)) {
    LOG_WARNING(logger_) << "OPC UA session activation failed"
                         << LOG_TAG("Reason", "ClientLockedOut")
                         << LOG_TAG("SessionId", session_id.ToString())
                         << LOG_TAG("Peer", request.peer);
    EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                     Status{StatusCode::Bad_UserAccessDenied},
                     "client locked out after repeated failures", request.peer);
    co_return co_await FailActivation(
        {}, session_id, Status{StatusCode::Bad_UserAccessDenied}, request.peer);
  }

  // Verify the client application signature for a secured session before any
  // user authentication or session resume (OPC UA Part 4 §5.7.3).
  if (!session.client_certificate.empty()) {
    if (request.client_signature.empty() ||
        !VerifyApplicationSignature(session.client_certificate,
                                    server_certificate, session.server_nonce,
                                    request.client_signature)) {
      LOG_WARNING(logger_) << "OPC UA session activation failed"
                           << LOG_TAG("Reason", "ApplicationSignatureInvalid")
                           << LOG_TAG("SessionId", session_id.ToString())
                           << LOG_TAG("Peer", request.peer);
      EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                       Status{StatusCode::Bad_ApplicationSignatureInvalid},
                       "application signature invalid", request.peer);
      co_return co_await FailActivation(
          std::move(lockout_keys), session_id,
          Status{StatusCode::Bad_ApplicationSignatureInvalid}, request.peer);
    }
  }

  if (session.activated) {
    // A Client may ask to change the user of a live Session, but a Server that
    // accepts the change "shall re-evaluate the permissions of all
    // MonitoredItems in Subscriptions assigned to the Session" (OPC UA Part 4
    // §5.7.3 ActivateSession,
    // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3). This
    // server does not change the user of a session — each subscription holds
    // the caller it was created for — so it refuses with the result code the
    // spec defines for that (Part 4 §5.7.3.3 Service results,
    // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3.3).
    // Answering Good while keeping the old identity, as the resume below used
    // to do for any token, would tell the Client it now runs as the new user
    // while every service still served the old one. The session is left as it
    // was; the Client opens a new session for the other user.
    if (IsIdentityChange(session, request)) {
      LOG_WARNING(logger_) << "OPC UA session activation failed"
                           << LOG_TAG("Reason", "IdentityChangeNotSupported")
                           << LOG_TAG("SessionId", session_id.ToString())
                           << LOG_TAG("UserId",
                                      UserIdTag(session.authentication_result))
                           << LOG_TAG("Peer", request.peer);
      EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id,
                       session.authentication_result.has_value()
                           ? session.authentication_result->user_id
                           : NodeId{},
                       Status{StatusCode::Bad_IdentityChangeNotSupported},
                       "user identity change not supported", request.peer);
      co_return ActivateSessionResponse{
          StatusCode::Bad_IdentityChangeNotSupported};
    }
    session.attached = true;
    session.expires_at = Now() + session.revised_timeout;
    // The session may have migrated to a new connection; refresh the recorded
    // peer so subsequent request logs attribute traffic to the right client.
    session.peer = request.peer;
    // Part 4 §5.7.3.2: an empty localeIds leaves the session's current
    // preferences in place, so only a non-empty list replaces them.
    if (!request.locale_ids.empty())
      session.locale_ids = request.locale_ids;
    session.service_context = session.service_context.with_peer(request.peer)
                                  .with_locale_ids(session.locale_ids);
    LOG_INFO(logger_) << "OPC UA session resumed"
                      << LOG_TAG("SessionId", session.session_id.ToString())
                      << LOG_TAG("AuthenticationToken",
                                 session.authentication_token.ToString())
                      << LOG_TAG("Attached", session.attached)
                      << LOG_TAG("UserId",
                                 UserIdTag(session.authentication_result))
                      << LOG_TAG("Peer", session.peer);
    co_return ActivateSessionResponse{
        .status = StatusCode::Good,
        .service_context = session.service_context,
        .authentication_result = session.authentication_result,
        .resumed = true,
    };
  }

  std::optional<AuthenticationResult> auth_result;
  std::optional<std::u16string> presented_user_name;
  if (!request.allow_anonymous && anonymous_only) {
    LOG_WARNING(logger_) << "OPC UA session activation failed"
                         << LOG_TAG("Reason", "UserTokenNotOffered")
                         << LOG_TAG("SessionId", session_id.ToString())
                         << LOG_TAG("Peer", request.peer);
    EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                     Status{StatusCode::Bad_IdentityTokenRejected},
                     "user token on an anonymous-only endpoint", request.peer);
    co_return co_await FailActivation(
        std::move(lockout_keys), session_id,
        Status{StatusCode::Bad_IdentityTokenRejected}, request.peer);
  }
  if (request.allow_anonymous && refuse_anonymous) {
    LOG_WARNING(logger_) << "OPC UA session activation failed"
                         << LOG_TAG("Reason", "AnonymousTokenNotOffered")
                         << LOG_TAG("SessionId", session_id.ToString())
                         << LOG_TAG("Peer", request.peer);
    EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                     Status{StatusCode::Bad_IdentityTokenRejected},
                     "anonymous token refused", request.peer);
    co_return co_await FailActivation(
        std::move(lockout_keys), session_id,
        Status{StatusCode::Bad_IdentityTokenRejected}, request.peer);
  }
  if (!request.allow_anonymous) {
    // Reject a UserNameIdentityToken whose password would travel in cleartext:
    // the SecureChannel is not Sign/SignAndEncrypt and the token password is
    // not itself encrypted (OPC UA Part 4 §7.40, Part 2 §4 confidentiality).
    if (require_encryption_for_password && !request.channel_secure &&
        request.password_encryption_algorithm.empty()) {
      LOG_WARNING(logger_) << "OPC UA session activation failed"
                           << LOG_TAG("Reason",
                                      "PasswordTokenOnUnsecuredChannel")
                           << LOG_TAG("SessionId", session_id.ToString())
                           << LOG_TAG("Peer", request.peer);
      EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                       Status{StatusCode::Bad_IdentityTokenRejected},
                       "password token on unsecured channel", request.peer);
      co_return co_await FailActivation(
          std::move(lockout_keys), session_id,
          Status{StatusCode::Bad_IdentityTokenRejected}, request.peer);
    }
    // Decrypt an encrypted UserNameIdentityToken password before checking
    // credentials.
    if (!request.password_encryption_algorithm.empty()) {
      auto password = RecoverEncryptedPassword(
          decrypt_user_token, request.encrypted_password, session.server_nonce);
      if (!password.ok()) {
        LOG_WARNING(logger_) << "OPC UA session activation failed"
                             << LOG_TAG("Reason", "UserTokenDecryptFailed")
                             << LOG_TAG("SessionId", session_id.ToString())
                             << LOG_TAG("Peer", request.peer);
        EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id,
                         NodeId{}, password.status(),
                         "user token decrypt failed", request.peer);
        co_return co_await FailActivation(std::move(lockout_keys), session_id,
                                          password.status(), request.peer);
      }
      request.password = ToLocalizedText(*password);
    }
    if (!request.user_name.has_value() || !request.password.has_value()) {
      LOG_WARNING(logger_) << "OPC UA session activation failed"
                           << LOG_TAG("Reason", "MissingCredentials")
                           << LOG_TAG("SessionId", session_id.ToString())
                           << LOG_TAG("AuthenticationToken",
                                      request.authentication_token.ToString())
                           << LOG_TAG("Peer", request.peer);
      EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                       Status{StatusCode::Bad_IdentityTokenRejected},
                       "missing credentials", request.peer);
      co_return co_await FailActivation(
          std::move(lockout_keys), session_id,
          Status{StatusCode::Bad_IdentityTokenRejected}, request.peer);
    }

    presented_user_name = request.user_name->text;
    auto auth = co_await authenticator->Authenticate(
        std::move(*request.user_name), std::move(*request.password));
    if (!auth.ok()) {
      LOG_WARNING(logger_) << "OPC UA session activation failed"
                           << LOG_TAG("Reason", "AuthenticationFailed")
                           << LOG_TAG("SessionId", session_id.ToString())
                           << LOG_TAG("AuthenticationToken",
                                      request.authentication_token.ToString())
                           << LOG_TAG("Peer", request.peer);
      EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                       auth.status(), "authentication failed", request.peer);
      co_return co_await FailActivation(std::move(lockout_keys), session_id,
                                        auth.status(), request.peer);
    }

    login_lockout_.RecordSuccess(lockout_keys);
    auth_result = *auth;
    if (!auth_result->multi_sessions) {
      // Only a session a connection is still serving makes the user "already
      // logged on". A *detached* session — one whose transport has gone away —
      // is a leftover nobody can reach: the client that owned it is gone, and
      // the only thing keeping it alive is the session timeout the server
      // grants for a reconnect that will never come (a closed browser tab, a
      // killed process, a dropped link). Counting those would lock a
      // single-session user out of their own account for the rest of that
      // timeout, with a status that blames them. So the gate looks at
      // attachment, and the leftovers are evicted below rather than honoured.
      if (HasAttachedSessionForUser(auth_result->user_id) &&
          !request.delete_existing) {
        LOG_WARNING(logger_)
            << "OPC UA session activation failed"
            << LOG_TAG("Reason", "UserAlreadyLoggedOn")
            << LOG_TAG("SessionId", session_id.ToString())
            << LOG_TAG("AuthenticationToken",
                       request.authentication_token.ToString())
            << LOG_TAG("UserId", auth_result->user_id.ToString())
            << LOG_TAG("Peer", request.peer);
        EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id,
                         auth_result->user_id,
                         Status{StatusCode::Bad_UserIsAlreadyLoggedOn},
                         "user already logged on", request.peer);
        co_return ActivateSessionResponse{
            StatusCode::Bad_UserIsAlreadyLoggedOn};
      }
      // The user is allowed exactly one session, and this activation is about
      // to become it — so nothing else may survive under that identity: the
      // detached leftovers always, and the attached one too when the client
      // passed deleteExisting. The session being activated is not yet
      // authenticated, so it never matches.
      [[maybe_unused]] const auto removed = RemoveSessionsByUser(
          auth_result->user_id,
          "OPC UA session removed for single-session user");
    }
  }

  // Re-find after the (possibly awaiting) authentication step: single-session
  // eviction above may have rehashed the map, invalidating `session`.
  session_it = sessions_.find(request.authentication_token);
  if (session_it == sessions_.end())
    co_return ActivateSessionResponse{SessionMissingStatus()};
  // cppcheck-suppress derefInvalidIteratorRedundantCheck
  auto& refreshed_session = session_it->second;

  // Part 4 §5.7.3.2: only a non-empty localeIds replaces what the session
  // already carries. The whole ServiceContext is rebuilt below, so the
  // preferences have to be re-applied to it either way.
  if (!request.locale_ids.empty())
    refreshed_session.locale_ids = request.locale_ids;

  refreshed_session.user_name =
      auth_result.has_value() ? std::move(presented_user_name) : std::nullopt;
  if (auth_result.has_value()) {
    refreshed_session.authentication_result = auth_result;
    refreshed_session.service_context =
        ServiceContext{}
            .with_user_id(auth_result->user_id)
            .with_user_rights(auth_result->user_rights)
            .with_peer(request.peer)
            .with_locale_ids(refreshed_session.locale_ids);
  } else {
    refreshed_session.service_context =
        ServiceContext{}
            .with_peer(request.peer)
            .with_locale_ids(refreshed_session.locale_ids);
  }
  refreshed_session.peer = request.peer;
  refreshed_session.activated = true;
  refreshed_session.attached = true;
  refreshed_session.expires_at = Now() + refreshed_session.revised_timeout;

  if (auth_result.has_value()) {
    LOG_INFO(logger_) << "OPC UA session activated"
                      << LOG_TAG("SessionId",
                                 refreshed_session.session_id.ToString())
                      << LOG_TAG(
                             "AuthenticationToken",
                             refreshed_session.authentication_token.ToString())
                      << LOG_TAG("UserId", auth_result->user_id.ToString())
                      << LOG_TAG("MultiSessions", auth_result->multi_sessions)
                      << LOG_TAG("Peer", refreshed_session.peer);
  } else {
    LOG_INFO(logger_) << "OPC UA anonymous session activated"
                      << LOG_TAG("SessionId",
                                 refreshed_session.session_id.ToString())
                      << LOG_TAG(
                             "AuthenticationToken",
                             refreshed_session.authentication_token.ToString())
                      << LOG_TAG("Peer", refreshed_session.peer);
  }

  EmitSessionAudit(SessionAuditKind::kActivateSuccess,
                   refreshed_session.session_id,
                   auth_result.has_value() ? auth_result->user_id : NodeId{},
                   Status{StatusCode::Good},
                   auth_result.has_value() ? "session activated"
                                           : "anonymous session activated",
                   refreshed_session.peer);

  co_return ActivateSessionResponse{
      .status = StatusCode::Good,
      .service_context = refreshed_session.service_context,
      .authentication_result = refreshed_session.authentication_result,
      .resumed = false,
  };
}

CloseSessionResponse ServerSessionManager::CloseSession(
    CloseSessionRequest request) {
  // Bound by the authenticationToken alone (see ActivateSession); the
  // conformant CloseSessionRequest carries no sessionId.
  auto* session = FindSessionState(request.authentication_token);
  if (!session) {
    LOG_WARNING(logger_) << "OPC UA session close failed"
                         << LOG_TAG("Reason", "SessionMissing")
                         << LOG_TAG("AuthenticationToken",
                                    request.authentication_token.ToString());
    return {.status = SessionMissingStatus()};
  }

  LOG_INFO(logger_) << "OPC UA session closed"
                    << LOG_TAG("SessionId", session->session_id.ToString())
                    << LOG_TAG("AuthenticationToken",
                               session->authentication_token.ToString())
                    << LOG_TAG("Attached", session->attached)
                    << LOG_TAG("UserId",
                               UserIdTag(session->authentication_result))
                    << LOG_TAG("Peer", session->peer);

  RemoveSessionByToken(request.authentication_token);
  return {.status = StatusCode::Good};
}

void ServerSessionManager::DetachSession(const NodeId& authentication_token) {
  if (auto* session = FindSessionState(authentication_token)) {
    session->attached = false;
    LOG_INFO(logger_) << "OPC UA session detached"
                      << LOG_TAG("SessionId", session->session_id.ToString())
                      << LOG_TAG("AuthenticationToken",
                                 session->authentication_token.ToString())
                      << LOG_TAG("UserId",
                                 UserIdTag(session->authentication_result))
                      << LOG_TAG("Peer", session->peer);
  }
}

void ServerSessionManager::TouchSession(const NodeId& authentication_token) {
  SessionState* session = FindSessionState(authentication_token);
  if (!session || !session->activated)
    return;
  session->expires_at = Now() + session->revised_timeout;
}

void ServerSessionManager::PruneExpiredSessions() {
  const auto now_time = Now();
  // Collect first, notify after: the sink reaches back into the session's
  // owner, and running it from inside the erase predicate would do that while
  // `sessions_` is mid-rehash.
  std::vector<NodeId> removed;
  std::erase_if(
      sessions_, [now_time, &removed](const auto& entry) {
        const auto expired = entry.second.expires_at <= now_time;
        if (expired) {
          LOG_INFO(logger_)
              << "OPC UA session expired"
              << LOG_TAG("SessionId", entry.second.session_id.ToString())
              << LOG_TAG("AuthenticationToken",
                         entry.second.authentication_token.ToString())
              << LOG_TAG("Activated", entry.second.activated)
              << LOG_TAG("Attached", entry.second.attached)
              << LOG_TAG("UserId",
                         UserIdTag(entry.second.authentication_result))
              << LOG_TAG("Peer", entry.second.peer);
          removed.push_back(entry.second.authentication_token);
        }
        return expired;
      });
  for (const auto& token : removed)
    NotifySessionRemoved(token);
}

void ServerSessionManager::SetSessionRemovedCallback(
    std::function<void(const NodeId&)> callback) {
  on_session_removed = std::move(callback);
}

std::optional<ServerSessionLookupResult> ServerSessionManager::FindSession(
    const NodeId& authentication_token) const {
  const auto* session = FindSessionState(authentication_token);
  if (!session)
    return std::nullopt;

  return ServerSessionLookupResult{
      .session_id = session->session_id,
      .authentication_token = session->authentication_token,
      .service_context = session->service_context,
      .authentication_result = session->authentication_result,
      .attached = session->attached,
      .activated = session->activated,
  };
}

Duration ServerSessionManager::ReviseTimeout(Duration requested) const {
  if (requested.is_zero())
    return default_timeout;
  return std::clamp(requested, min_timeout, max_timeout);
}

NodeId ServerSessionManager::MakeSessionId() {
  return {next_session_id_++, session_namespace_index};
}

NodeId ServerSessionManager::MakeAuthenticationToken() {
  return {next_token_id_++, token_namespace_index};
}

ByteString ServerSessionManager::MakeServerNonce() const {
  // OPC UA Part 4 §5.7.2 requires the server nonce to be a cryptographically
  // random value of at least the active SecurityPolicy's nonce length (32
  // bytes for Basic256Sha256). The client signs (serverCertificate ||
  // serverNonce) in ActivateSession, so a predictable nonce would let an
  // attacker forge that signature.
  constexpr std::size_t kServerNonceLength = 32;
  auto nonce = binary::crypto::GenerateNonce(kServerNonceLength);
  if (!nonce.ok()) {
    LOG_WARNING(logger_) << "OPC UA server nonce generation failed";
    return ByteString(kServerNonceLength, 0);
  }
  return std::move(*nonce);
}

ServerSessionManager::SessionState* ServerSessionManager::FindSessionState(
    const NodeId& authentication_token) {
  auto it = sessions_.find(authentication_token);
  return it != sessions_.end() ? &it->second : nullptr;
}

const ServerSessionManager::SessionState*
ServerSessionManager::FindSessionState(
    const NodeId& authentication_token) const {
  auto it = sessions_.find(authentication_token);
  return it != sessions_.end() ? &it->second : nullptr;
}

std::size_t ServerSessionManager::CloseUserSessions(const NodeId& user_id) {
  return RemoveSessionsByUser(user_id,
                              "OPC UA session closed: its user lost access");
}

std::size_t ServerSessionManager::RemoveSessionsByUser(
    const NodeId& user_id,
    std::string_view reason) {
  // Collect first, notify after — see PruneExpiredSessions.
  std::vector<NodeId> removed;
  std::erase_if(sessions_, [&user_id, &removed, reason](const auto& entry) {
    if (!entry.second.authentication_result.has_value() ||
        entry.second.authentication_result->user_id != user_id) {
      return false;
    }
    LOG_INFO(logger_) << reason
                      << LOG_TAG("SessionId",
                                 entry.second.session_id.ToString())
                      << LOG_TAG("AuthenticationToken",
                                 entry.second.authentication_token.ToString())
                      << LOG_TAG("Attached", entry.second.attached)
                      << LOG_TAG("UserId", user_id.ToString())
                      << LOG_TAG("Peer", entry.second.peer);
    removed.push_back(entry.second.authentication_token);
    return true;
  });
  for (const auto& token : removed)
    NotifySessionRemoved(token);
  return removed.size();
}

bool ServerSessionManager::HasAttachedSessionForUser(
    const NodeId& user_id) const {
  return std::any_of(
      sessions_.begin(), sessions_.end(), [&user_id](const auto& entry) {
        return entry.second.attached &&
               entry.second.authentication_result.has_value() &&
               entry.second.authentication_result->user_id == user_id;
      });
}

void ServerSessionManager::RemoveSessionByToken(
    const NodeId& authentication_token) {
  auto* session = FindSessionState(authentication_token);
  if (!session)
    return;

  LOG_INFO(logger_) << "OPC UA session forgotten"
                    << LOG_TAG("SessionId", session->session_id.ToString())
                    << LOG_TAG("AuthenticationToken",
                               session->authentication_token.ToString())
                    << LOG_TAG("UserId",
                               UserIdTag(session->authentication_result))
                    << LOG_TAG("Peer", session->peer);
  sessions_.erase(authentication_token);
  NotifySessionRemoved(authentication_token);
}

void ServerSessionManager::NotifySessionRemoved(
    const NodeId& authentication_token) const {
  if (on_session_removed)
    on_session_removed(authentication_token);
}

std::vector<std::string> ServerSessionManager::LockoutKeys(
    const std::string& peer,
    const ByteString& client_certificate) {
  std::vector<std::string> keys;
  if (!peer.empty())
    keys.push_back("ip:" + PeerAddress(peer));
  if (!client_certificate.empty()) {
    auto certificate =
        binary::crypto::LoadDerCertificate(ByteSpan(client_certificate));
    auto thumbprint =
        certificate.ok()
            ? binary::crypto::CertificateThumbprint(*certificate)
            : StatusOr<ByteString>{Status{StatusCode::Bad_InvalidArgument}};
    if (thumbprint.ok()) {
      static constexpr char kHex[] = "0123456789abcdef";
      std::string key = "cert:";
      for (const auto byte : *thumbprint) {
        const auto b = static_cast<std::uint8_t>(byte);
        key += kHex[b >> 4];
        key += kHex[b & 0x0f];
      }
      keys.push_back(std::move(key));
    }
  }
  return keys;
}

// static
bool ServerSessionManager::IsIdentityChange(
    const SessionState& session,
    const ActivateSessionRequest& request) {
  // Every decoded wire ActivateSession names an identity: an Anonymous or a
  // null token sets `allow_anonymous` (session_conversion.cpp, Part 4
  // §5.7.3.2), a UserName token sets `user_name`. A request with neither
  // comes only from an in-process caller re-attaching the session, and names
  // no identity to change to.
  if (request.allow_anonymous)
    return session.user_name.has_value();
  if (request.user_name.has_value())
    return session.user_name != request.user_name->text;
  return false;
}

Awaitable<ActivateSessionResponse> ServerSessionManager::FailActivation(
    std::vector<std::string> keys,
    const NodeId& session_id,
    Status status,
    std::string peer) {
  if (!keys.empty() && login_lockout_.RecordFailure(keys)) {
    LOG_WARNING(logger_) << "OPC UA client locked out after repeated "
                            "identity-token failures"
                         << LOG_TAG("SessionId", session_id.ToString())
                         << LOG_TAG("Peer", peer);
    EmitSessionAudit(SessionAuditKind::kActivateFailure, session_id, NodeId{},
                     Status{StatusCode::Bad_UserAccessDenied},
                     "client locked out after repeated failures", peer);
  }
  if (sleep && !failure_delay.is_zero())
    co_await sleep(failure_delay);
  co_return ActivateSessionResponse{status};
}

void ServerSessionManager::EmitSessionAudit(SessionAuditKind kind,
                                            const NodeId& session_id,
                                            const NodeId& user_id,
                                            Status status,
                                            std::string message,
                                            std::string peer) const {
  if (!on_audit_event)
    return;
  on_audit_event(SessionAuditEvent{.kind = kind,
                                   .session_id = session_id,
                                   .user_id = user_id,
                                   .status = status,
                                   .message = std::move(message),
                                   .peer = std::move(peer)});
}

}  // namespace opcua
