#pragma once

#include "opcua/base/awaitable.h"
#include "opcua/services/service_context.h"
#include "opcua/session/authentication.h"
#include "opcua/session/login_lockout.h"
#include "opcua/types/date_time.h"
#include "opcua/types/endpoint_description.h"
#include "opcua/types/status.h"
#include "opcua/types/status_or.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace opcua {

struct CreateSessionRequest {
  Duration requested_timeout = Duration::FromMinutes(10);
  // The URL the client used to reach this server, as it sent it in the request
  // body (OPC UA Part 4 §5.7.2 CreateSession,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2). The
  // server answers with `serverEndpoints` the *caller* can dial, so this is
  // what those endpoint URLs are made reachable against — the same role the
  // endpointUrl parameter plays in GetEndpoints.
  std::string endpoint_url;
  // Client application instance certificate (DER) and a fresh client nonce.
  // Empty under SecurityPolicy=None; populated for a secured session so the
  // server can verify the ActivateSession clientSignature (OPC UA Part 4
  // §5.7.2).
  ByteString client_certificate;
  ByteString client_nonce;
  // SecureChannel binding, filled by the runtime from the connection (not on
  // the wire). When `channel_secure` is set the server requires the body's
  // `client_certificate` to match `channel_certificate` (the certificate the
  // SecureChannel already validated), guarding against a client presenting a
  // different certificate at the session layer than at the channel layer.
  bool channel_secure = false;
  ByteString channel_certificate;
  // Remote network peer of the connection carrying this request
  // ("address:port"), filled by the runtime from the connection (not on the
  // wire). Empty when the transport has no network peer.
  std::string peer;
};

struct CreateSessionResponse {
  Status status{StatusCode::Good};
  NodeId session_id;
  NodeId authentication_token;
  ByteString server_nonce;
  // Server application instance certificate (DER). The client signs
  // (server_certificate || server_nonce) in ActivateSession.
  ByteString server_certificate;
  Duration revised_timeout;
  // serverSignature (SignatureData): the server's signature over
  // (client_certificate || client_nonce) with the private key of
  // `server_certificate`, so the client can tell the server holds that key
  // (OPC UA Part 4 §5.7.2 CreateSession,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2; the data
  // signed is the legacy calculation of §6.1.8 Calculating Signatures used in
  // CreateSession and ActivateSession, Table 102,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/6.1.8). Empty
  // under SecurityMode None, where §5.7.2 says it is not generated.
  std::string server_signature_algorithm;
  ByteString server_signature;
  // Every Endpoint this server exposes, made reachable for the caller (OPC UA
  // Part 4 §5.7.2 CreateSession,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2). A client
  // keeps this list to detect a tampered GetEndpoints response and — the case
  // this repairs — to re-establish the session after the transport drops, so
  // an unreachable URL here strands it exactly like an unreachable
  // GetEndpoints answer would. Filled by the runtime, which owns the endpoint
  // set; the session manager leaves it empty.
  std::vector<EndpointDescription> server_endpoints;
};

struct ActivateSessionRequest {
  NodeId session_id;
  NodeId authentication_token;
  std::optional<LocalizedText> user_name;
  std::optional<LocalizedText> password;
  bool delete_existing = false;
  bool allow_anonymous = false;
  // SecureChannel binding, filled by the runtime from the connection (not on
  // the wire): true when this request arrived on a Sign/SignAndEncrypt channel.
  // Used to reject a cleartext password token when encryption is required.
  bool channel_secure = false;
  // clientSignature (SignatureData): the client's signature over
  // (server_certificate || server_nonce) using the SecureChannel's asymmetric
  // signature algorithm. Empty under SecurityPolicy=None.
  std::string client_signature_algorithm;
  ByteString client_signature;
  // Encrypted UserNameIdentityToken password. When
  // `password_encryption_algorithm` is non-empty the password is not in
  // `password` above but here as RSA-OAEP ciphertext of
  // [length(UInt32 LE) || password || server_nonce] under the server
  // certificate (OPC UA Part 4 §7.40.2.2 Legacy Encrypted Token Secret Format,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.40.2.2). The
  // manager decrypts it.
  ByteString encrypted_password;
  std::string password_encryption_algorithm;
  // policyId of the UserTokenPolicy the token follows (OPC UA Part 4 §7.41
  // UserTokenPolicy,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.41). Set by a
  // client that knows the endpoint's policies; empty otherwise, and not
  // consulted by the server.
  std::string user_token_policy_id;
  // Remote network peer of the connection carrying this request
  // ("address:port"), filled by the runtime from the connection (not on the
  // wire). Recorded on the session (a session can migrate to a new connection
  // on re-activation) and exposed via ServiceContext::peer().
  std::string peer;
  // localeIds: the locales the client wants server-supplied LocalizedText in,
  // most preferred first. Part 4 §5.7.3.2 makes this sticky for the session —
  // "This parameter only needs to be specified during the first call to
  // ActivateSession […] If it is null or empty the Server shall keep using
  // the current localeIds for the Session" — so an empty list here means
  // "unchanged", never "clear".
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3.2
  std::vector<std::string> locale_ids;
};

struct ActivateSessionResponse {
  Status status{StatusCode::Good};
  ServiceContext service_context;
  std::optional<AuthenticationResult> authentication_result;
  bool resumed = false;
};

struct CloseSessionRequest {
  NodeId session_id;
  NodeId authentication_token;
};

struct CloseSessionResponse {
  Status status{StatusCode::Good};
};

struct ServerSessionLookupResult {
  NodeId session_id;
  NodeId authentication_token;
  ServiceContext service_context;
  std::optional<AuthenticationResult> authentication_result;
  bool attached = false;
  bool activated = false;
};

// Kind of session-activation audit record (OPC UA Part 5 §6.4). The server maps
// this to a concrete AuditEventType in the address space, keeping the session
// manager decoupled from the events subsystem.
enum class SessionAuditKind {
  kActivateSuccess,
  kActivateFailure,
};

// A security-audit record the session manager hands to the server via the
// on_audit_event sink (Part 2 §4.14 auditability). Carries only opcuapp types.
struct SessionAuditEvent {
  SessionAuditKind kind = SessionAuditKind::kActivateFailure;
  NodeId session_id;
  NodeId user_id;       // null for anonymous or a pre-authentication failure
  Status status;        // the ActivateSession result
  std::string message;  // short human-readable reason
  // Remote network peer that issued the ActivateSession ("address:port");
  // empty when the transport has no network peer. Identifies the source of a
  // security-relevant event (Part 2 §4.14 auditability).
  std::string peer;
};

struct ServerSessionManagerContext {
  std::shared_ptr<CoroutineAuthenticator> authenticator;
  // Server application instance certificate (DER). When non-empty, the client
  // signs (server_certificate || server_nonce) and the manager verifies that
  // clientSignature in ActivateSession. Empty under SecurityPolicy=None.
  ByteString server_certificate;
  // Decrypts an encrypted UserNameIdentityToken password with the server
  // private key (RSA-OAEP). Null when the server has no certificate; an
  // encrypted token is then rejected.
  std::function<StatusOr<ByteString>(std::span<const std::uint8_t>)>
      decrypt_user_token;
  // Signs with the server private key (RSA-PKCS#1-SHA256, the
  // AsymmetricSignatureAlgorithm of every policy this stack offers) for the
  // CreateSession serverSignature. Null when the server has no certificate;
  // the signature is then left empty, which a client on a secured channel
  // rejects.
  std::function<StatusOr<ByteString>(std::span<const std::uint8_t>)>
      sign_with_server_key;
  // When set, a UserNameIdentityToken is rejected unless its secret is
  // protected — either the SecureChannel is Sign/SignAndEncrypt or the token
  // password is itself encrypted — so passwords never travel in cleartext
  // (OPC UA Part 4 §7.40 UserIdentityToken, Part 2 §4 confidentiality).
  bool require_encryption_for_password = false;
  // Optional sink for session-activation audit records. Null disables auditing.
  std::function<void(const SessionAuditEvent&)> on_audit_event;
  // Optional sink invoked with the authenticationToken of every session the
  // manager drops, whatever the reason: an explicit CloseSession, expiry, or
  // single-session eviction. Whoever owns the per-session state that lives
  // outside this manager — the runtime's subscriptions and continuation
  // points — wires this so that state is released with the session instead of
  // outliving it. Set it with SetSessionRemovedCallback when the owner is
  // constructed after the manager. Null disables the notification.
  std::function<void(const NodeId&)> on_session_removed;
  // When set, only an AnonymousIdentityToken may activate a session: a
  // UserNameIdentityToken is refused with Bad_IdentityTokenRejected before any
  // authenticator runs, so no password is ever evaluated on this manager. For a
  // listener that advertises only the Anonymous UserTokenPolicy (OPC UA Part 4
  // §7.41 UserTokenPolicy,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.41), so a client
  // that ignores the advertisement is refused rather than authenticated.
  bool anonymous_only = false;
  // The opposite: an AnonymousIdentityToken is refused with
  // Bad_IdentityTokenRejected, so every session belongs to an authenticated
  // user. For a server that advertises no Anonymous UserTokenPolicy (OPC UA
  // Part 4 §7.41 UserTokenPolicy,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.41; the token
  // itself is §7.40.3 AnonymousIdentityToken,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.40.3), so a
  // client that ignores the advertisement is refused rather than admitted.
  bool refuse_anonymous = false;
  // Caps on concurrent sessions, all peers and per peer address. Zero means
  // unlimited. A CreateSession over either is refused with
  // Bad_TooManySessions (OPC UA Part 4 §5.7.2.3 Service results,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2.3).
  std::size_t max_sessions = 0;
  std::size_t max_sessions_per_peer = 0;
  // How long a created session may wait for its first ActivateSession before it
  // is dropped. Zero means the revised session timeout, which is what every
  // session got before this existed; a public listener sets it short so a peer
  // cannot hold sessions it never activates.
  Duration activation_timeout;
  // Lockout after repeated identity-token failures (OPC UA Part 4 §7.40.2.1,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.40.2.1). On by
  // default: the paragraph is a "shall".
  LoginLockoutPolicy lockout;
  // Fixed delay before answering a failed ActivateSession, so credentials
  // cannot be probed at wire speed. Part 4 §5.7.3.1 offers "delaying the
  // Service response when the validation of a user identity fails" as the
  // alternative to lockout; this server does both. Applied only when `sleep`
  // is set, since only the owner has an executor to wait on.
  Duration failure_delay;
  std::function<Awaitable<void>(Duration)> sleep;
  std::function<DateTime()> now = &DateTime::Now;
  Duration default_timeout = Duration::FromMinutes(10);
  Duration min_timeout = Duration::FromSeconds(30);
  Duration max_timeout = Duration::FromHours(1);
  NamespaceIndex session_namespace_index = 2;
  NamespaceIndex token_namespace_index = 3;
};

class ServerSessionManager : private ServerSessionManagerContext {
 public:
  explicit ServerSessionManager(ServerSessionManagerContext&& context);

  [[nodiscard]] Awaitable<CreateSessionResponse> CreateSession(
      CreateSessionRequest request = {});
  [[nodiscard]] Awaitable<ActivateSessionResponse> ActivateSession(
      ActivateSessionRequest request);
  [[nodiscard]] CloseSessionResponse CloseSession(CloseSessionRequest request);

  void DetachSession(const NodeId& authentication_token);
  void PruneExpiredSessions();

  // Restarts an activated session's timeout: the client has just issued a
  // Service request on it. OPC UA Part 4 §5.7.2 CreateSession: "Sessions are
  // terminated by the Server automatically if the Client fails to issue a
  // Service request on the Session within the timeout period",
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2
  // A token naming no session, or a session not yet activated, is ignored.
  void TouchSession(const NodeId& authentication_token);

  // Installs (or clears, when null) the sink described by
  // ServerSessionManagerContext::on_session_removed. Exists because the owner
  // of the out-of-manager session state — the runtime — is constructed after
  // the manager and holds only a reference to it. The owner must clear the
  // sink before it dies.
  void SetSessionRemovedCallback(std::function<void(const NodeId&)> callback);

  [[nodiscard]] std::optional<ServerSessionLookupResult> FindSession(
      const NodeId& authentication_token) const;

  // Drops every session authenticated as `user_id`, attached or not, and
  // returns how many went. For the owner of the user accounts to call when
  // one loses access (deleted, disabled, demoted): the identity was checked
  // once, at ActivateSession, so nothing else ends a revoked user's session
  // before it times out. Each removal reaches on_session_removed, and the
  // next request on its authenticationToken fails Bad_SessionIdInvalid
  // (OPC UA Part 4 §7.38.2 Common StatusCodes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.2).
  std::size_t CloseUserSessions(const NodeId& user_id);

 private:
  struct SessionState {
    NodeId session_id;
    NodeId authentication_token;
    ByteString server_nonce;
    // Client application instance certificate (DER) captured at CreateSession.
    // Non-empty marks a secured session whose ActivateSession clientSignature
    // must verify.
    ByteString client_certificate;
    Duration revised_timeout;
    DateTime expires_at;
    ServiceContext service_context;
    std::optional<AuthenticationResult> authentication_result;
    // The UserName the session was activated with; nullopt for an anonymous
    // session. A later ActivateSession is compared against it to tell a resume
    // from a change of user, which this server refuses (see ActivateSession).
    std::optional<std::u16string> user_name;
    bool activated = false;
    bool attached = false;
    // Remote network peer of the connection the session was last created or
    // activated on ("address:port"); empty when unknown.
    std::string peer;
    // The session's negotiated locale preferences, most preferred first. Set
    // by the first ActivateSession that names any and replaced only by a
    // later one that names any (Part 4 §5.7.3.2); mirrored onto
    // `service_context` so every service call sees them.
    std::vector<std::string> locale_ids;
  };

  // True when an ActivateSession on the already-activated `session` presents
  // a user identity other than the one the session was activated with.
  [[nodiscard]] static bool IsIdentityChange(
      const SessionState& session,
      const ActivateSessionRequest& request);

  [[nodiscard]] DateTime Now() const { return now(); }
  [[nodiscard]] Duration ReviseTimeout(Duration requested) const;
  [[nodiscard]] NodeId MakeSessionId();
  [[nodiscard]] NodeId MakeAuthenticationToken();
  [[nodiscard]] ByteString MakeServerNonce() const;
  [[nodiscard]] SessionState* FindSessionState(
      const NodeId& authentication_token);
  [[nodiscard]] const SessionState* FindSessionState(
      const NodeId& authentication_token) const;
  // Drops every session authenticated as `user_id`, returning how many went;
  // `reason` is logged with each. Used by the single-session gate, which
  // evicts what it found rather than leaving a second session for the same
  // user behind, and by CloseUserSessions.
  std::size_t RemoveSessionsByUser(const NodeId& user_id,
                                   std::string_view reason);
  // Whether `user_id` has a session a connection is still serving. A detached
  // session — one whose transport is gone — deliberately does not count; see
  // the single-session gate in ActivateSession.
  [[nodiscard]] bool HasAttachedSessionForUser(const NodeId& user_id) const;
  void RemoveSessionByToken(const NodeId& authentication_token);
  // Hands `authentication_token` to on_session_removed when one is installed.
  void NotifySessionRemoved(const NodeId& authentication_token) const;
  // The LoginLockout keys identifying the client behind `peer` and, on a
  // secured session, its application instance certificate.
  [[nodiscard]] static std::vector<std::string> LockoutKeys(
      const std::string& peer,
      const ByteString& client_certificate);
  // Records an identity-token failure against `keys`, emits the lockout audit
  // when this failure locked the client out, waits out `failure_delay`, and
  // returns `status` for the caller to answer with.
  [[nodiscard]] Awaitable<ActivateSessionResponse> FailActivation(
      std::vector<std::string> keys,
      const NodeId& session_id,
      Status status,
      std::string peer);

  // Builds a SessionAuditEvent and hands it to on_audit_event when set.
  void EmitSessionAudit(SessionAuditKind kind,
                        const NodeId& session_id,
                        const NodeId& user_id,
                        Status status,
                        std::string message,
                        std::string peer) const;

  std::unordered_map<NodeId, SessionState> sessions_;
  LoginLockout login_lockout_;
  UInt32 next_session_id_ = 1;
  UInt32 next_token_id_ = 1;
};

}  // namespace opcua
