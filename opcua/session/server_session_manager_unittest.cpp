#include "opcua/session/server_session_manager.h"

#include "opcua/base/test/awaitable_test.h"
#include "opcua/base/test/test_executor.h"
#include "opcua/session/authentication_adapters.h"
#include "opcua/transport/binary/crypto.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace opcua {
namespace {

std::span<const std::uint8_t> ByteSpan(const opcua::ByteString& v) {
  return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size()};
}

// A self-signed RSA client identity: its certificate (DER) and private key.
struct ClientIdentity {
  opcua::ByteString certificate_der;
  binary::crypto::PrivateKey private_key;
};

ClientIdentity GenerateClientIdentity() {
  EVP_PKEY* key = nullptr;
  EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
  EVP_PKEY_keygen_init(kctx);
  EVP_PKEY_CTX_set_rsa_keygen_bits(kctx, 2048);
  EVP_PKEY_keygen(kctx, &key);
  EVP_PKEY_CTX_free(kctx);

  X509* cert = X509_new();
  ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
  X509_gmtime_adj(X509_get_notBefore(cert), 0);
  X509_gmtime_adj(X509_get_notAfter(cert), 60 * 60 * 24 * 30);
  X509_set_pubkey(cert, key);
  X509_NAME* name = X509_get_subject_name(cert);
  X509_NAME_add_entry_by_txt(
      name, "CN", MBSTRING_ASC,
      reinterpret_cast<const unsigned char*>("opc-ua-client"), -1, -1, 0);
  X509_set_issuer_name(cert, name);
  X509_sign(cert, key, EVP_sha256());

  std::string cert_pem;
  std::string key_pem;
  {
    BIO* bio = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(bio, cert);
    char* data = nullptr;
    const auto len = BIO_get_mem_data(bio, &data);
    cert_pem.assign(data, len);
    BIO_free(bio);
  }
  {
    BIO* bio = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
    char* data = nullptr;
    const auto len = BIO_get_mem_data(bio, &data);
    key_pem.assign(data, len);
    BIO_free(bio);
  }
  X509_free(cert);
  EVP_PKEY_free(key);

  auto certificate = binary::crypto::LoadPemCertificate(cert_pem);
  auto private_key = binary::crypto::LoadPemPrivateKey(key_pem);
  auto der = binary::crypto::CertificateDer(*certificate);
  return ClientIdentity{.certificate_der = std::move(*der),
                        .private_key = std::move(*private_key)};
}

// RSA-PKCS#1-SHA256 over (server_certificate || server_nonce).
opcua::ByteString SignActivation(const binary::crypto::PrivateKey& key,
                                 const opcua::ByteString& server_certificate,
                                 const opcua::ByteString& server_nonce) {
  opcua::ByteString data;
  data.insert(data.end(), server_certificate.begin(), server_certificate.end());
  data.insert(data.end(), server_nonce.begin(), server_nonce.end());
  return *binary::crypto::RsaPkcs1Sha256Sign(key, ByteSpan(data));
}

// Encrypts a UserNameIdentityToken password: RSA-OAEP of
// [length(UInt32 LE) || password || server_nonce] under the server public key.
opcua::ByteString EncryptUserToken(
    const binary::crypto::PrivateKey& server_public_key,
    const std::string& password,
    const opcua::ByteString& server_nonce) {
  const std::uint32_t length =
      static_cast<std::uint32_t>(password.size() + server_nonce.size());
  opcua::ByteString plain;
  plain.push_back(static_cast<char>(length & 0xff));
  plain.push_back(static_cast<char>((length >> 8) & 0xff));
  plain.push_back(static_cast<char>((length >> 16) & 0xff));
  plain.push_back(static_cast<char>((length >> 24) & 0xff));
  plain.insert(plain.end(), password.begin(), password.end());
  plain.insert(plain.end(), server_nonce.begin(), server_nonce.end());
  return *binary::crypto::RsaOaepEncrypt(server_public_key, ByteSpan(plain));
}

// Builds a session manager whose user-token decryptor uses `server_key`.
ServerSessionManager MakeTokenDecryptingManager(
    const opcua::ByteString& server_certificate_der,
    std::shared_ptr<binary::crypto::PrivateKey> server_key,
    std::function<opcua::DateTime()> now) {
  return ServerSessionManager{{
      .authenticator = opcua::MakeCoroutineAuthenticator(
          [](opcua::LocalizedText user_name, opcua::LocalizedText password)
              -> opcua::Awaitable<
                  opcua::StatusOr<opcua::AuthenticationResult>> {
            EXPECT_EQ(user_name, opcua::LocalizedText{u"operator"});
            EXPECT_EQ(password, opcua::LocalizedText{u"secret"});
            co_return opcua::AuthenticationResult{
                .user_id = opcua::NodeId{7, 4}, .multi_sessions = true};
          }),
      .server_certificate = server_certificate_der,
      .decrypt_user_token =
          [server_key = std::move(server_key)](
              std::span<const std::uint8_t> ciphertext) {
            return binary::crypto::RsaOaepDecrypt(*server_key, ciphertext);
          },
      .now = std::move(now),
      .min_timeout = opcua::Duration::FromSeconds(10),
  }};
}

class ServerSessionManagerTest : public testing::Test {
 protected:
  opcua::DateTime now_ = opcua::DateTime::Now();
  opcua::TestExecutor executor_;

  ServerSessionManager MakeManager() {
    return ServerSessionManager{{
        .authenticator = opcua::MakeCoroutineAuthenticator(
            [](opcua::LocalizedText user_name, opcua::LocalizedText password)
                -> opcua::Awaitable<
                    opcua::StatusOr<opcua::AuthenticationResult>> {
              EXPECT_EQ(user_name, opcua::LocalizedText{u"operator"});
              EXPECT_EQ(password, opcua::LocalizedText{u"secret"});
              co_return opcua::AuthenticationResult{
                  .user_id = opcua::NodeId{42, 4}, .multi_sessions = true};
            }),
        .now = [this] { return now_; },
        .min_timeout = opcua::Duration::FromSeconds(10),
    }};
  }
};

TEST_F(ServerSessionManagerTest, ActivatesDetachesResumesAndClosesSession) {
  auto manager = MakeManager();

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  EXPECT_EQ(created.status.code(), opcua::StatusCode::Good);
  EXPECT_FALSE(created.session_id.is_null());
  EXPECT_FALSE(created.authentication_token.is_null());

  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .password = opcua::LocalizedText{u"secret"},
                 }));
  EXPECT_EQ(activated.status.code(), opcua::StatusCode::Good);
  EXPECT_FALSE(activated.resumed);
  ASSERT_TRUE(activated.authentication_result.has_value());
  EXPECT_EQ(activated.authentication_result->user_id, opcua::NodeId(42, 4));

  manager.DetachSession(created.authentication_token);
  const auto detached = manager.FindSession(created.authentication_token);
  ASSERT_TRUE(detached.has_value());
  EXPECT_FALSE(detached->attached);

  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                 }));
  EXPECT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  EXPECT_TRUE(resumed.resumed);

  const auto closed = manager.CloseSession(
      {.session_id = created.session_id,
       .authentication_token = created.authentication_token});
  EXPECT_EQ(closed.status.code(), opcua::StatusCode::Good);
  EXPECT_FALSE(manager.FindSession(created.authentication_token).has_value());
}

// CloseUserSessions ends every session of the user, attached or detached, so
// an account deleted, disabled or demoted on the server does not keep a
// session it activated before (superproject backlog 1168).
TEST_F(ServerSessionManagerTest, CloseUserSessionsEndsEverySessionOfTheUser) {
  auto manager = MakeManager();
  std::vector<opcua::NodeId> removed;
  manager.SetSessionRemovedCallback(
      [&removed](const opcua::NodeId& token) { removed.push_back(token); });

  std::vector<opcua::NodeId> tokens;
  for (int i = 0; i < 2; ++i) {
    const auto created =
        opcua::WaitAwaitable(executor_, manager.CreateSession({}));
    const auto activated = opcua::WaitAwaitable(
        executor_, manager.ActivateSession({
                       .session_id = created.session_id,
                       .authentication_token = created.authentication_token,
                       .user_name = opcua::LocalizedText{u"operator"},
                       .password = opcua::LocalizedText{u"secret"},
                   }));
    ASSERT_EQ(activated.status.code(), opcua::StatusCode::Good);
    tokens.push_back(created.authentication_token);
  }
  manager.DetachSession(tokens[1]);

  EXPECT_EQ(manager.CloseUserSessions(opcua::NodeId{43, 4}), 0u);
  EXPECT_TRUE(manager.FindSession(tokens[0]).has_value());
  EXPECT_TRUE(removed.empty());

  EXPECT_EQ(manager.CloseUserSessions(opcua::NodeId{42, 4}), 2u);
  EXPECT_FALSE(manager.FindSession(tokens[0]).has_value());
  EXPECT_FALSE(manager.FindSession(tokens[1]).has_value());
  EXPECT_EQ(removed.size(), 2u);

  manager.SetSessionRemovedCallback(nullptr);
}

// localeIds: OPC UA Part 4 §5.7.3.2 makes the parameter sticky for the life of
// the Session — "This parameter only needs to be specified during the first
// call to ActivateSession […] If it is null or empty the Server shall keep
// using the current localeIds for the Session".
// https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3.2

TEST_F(ServerSessionManagerTest, ActivationRecordsTheRequestedLocales) {
  auto manager = MakeManager();
  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));

  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .password = opcua::LocalizedText{u"secret"},
                     .locale_ids = {"en-GB", "en"},
                 }));

  ASSERT_EQ(activated.status.code(), opcua::StatusCode::Good);
  EXPECT_EQ((std::vector<std::string>{"en-GB", "en"}),
            activated.service_context.locale_ids());
}

TEST_F(ServerSessionManagerTest, AnEmptyLocaleListKeepsTheSessionsLocales) {
  // The sticky rule: a resumed session that names no locales keeps the ones
  // it was activated with, rather than falling back to "any".
  auto manager = MakeManager();
  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  opcua::WaitAwaitable(executor_,
                       manager.ActivateSession({
                           .session_id = created.session_id,
                           .authentication_token = created.authentication_token,
                           .user_name = opcua::LocalizedText{u"operator"},
                           .password = opcua::LocalizedText{u"secret"},
                           .locale_ids = {"ru"},
                       }));

  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                 }));

  ASSERT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  ASSERT_TRUE(resumed.resumed);
  EXPECT_EQ((std::vector<std::string>{"ru"}),
            resumed.service_context.locale_ids());
}

TEST_F(ServerSessionManagerTest,
       ANonEmptyLocaleListReplacesTheSessionsLocales) {
  // §5.7.3.2 allows a client to change language on a later ActivateSession,
  // which is the only way to change it without a new session.
  auto manager = MakeManager();
  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  opcua::WaitAwaitable(executor_,
                       manager.ActivateSession({
                           .session_id = created.session_id,
                           .authentication_token = created.authentication_token,
                           .user_name = opcua::LocalizedText{u"operator"},
                           .password = opcua::LocalizedText{u"secret"},
                           .locale_ids = {"ru"},
                       }));

  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .locale_ids = {"en"},
                 }));

  ASSERT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  EXPECT_EQ((std::vector<std::string>{"en"}),
            resumed.service_context.locale_ids());
}

TEST_F(ServerSessionManagerTest, LocalesSurviveADetachAndResume) {
  // A session that loses its transport and comes back on another connection
  // keeps its language; the resume path rebuilds the ServiceContext, so this
  // pins that the rebuild does not drop the field.
  auto manager = MakeManager();
  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  opcua::WaitAwaitable(executor_,
                       manager.ActivateSession({
                           .session_id = created.session_id,
                           .authentication_token = created.authentication_token,
                           .user_name = opcua::LocalizedText{u"operator"},
                           .password = opcua::LocalizedText{u"secret"},
                           .locale_ids = {"en"},
                       }));
  manager.DetachSession(created.authentication_token);

  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .peer = "10.0.0.2:4840",
                 }));

  ASSERT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  EXPECT_EQ((std::vector<std::string>{"en"}),
            resumed.service_context.locale_ids());
  // The peer still refreshes; the locales are sticky, the connection is not.
  EXPECT_EQ("10.0.0.2:4840", resumed.service_context.peer());
}

TEST_F(ServerSessionManagerTest, ASessionWithNoLocalesReportsNone) {
  // Part 4 §5.4's "any one that it has" case must reach the server as an
  // empty list, never as a default the client did not choose.
  auto manager = MakeManager();
  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));

  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .password = opcua::LocalizedText{u"secret"},
                 }));

  ASSERT_EQ(activated.status.code(), opcua::StatusCode::Good);
  EXPECT_TRUE(activated.service_context.locale_ids().empty());
}

// The single-session gate (AuthenticationResult::multi_sessions == false) and
// what it counts as "already logged on".
class ServerSessionManagerSingleSessionTest : public testing::Test {
 protected:
  opcua::DateTime now_ = opcua::DateTime::Now();
  opcua::TestExecutor executor_;
  // Every authentication token the manager reported through
  // on_session_removed, in removal order.
  std::vector<opcua::NodeId> removed_;

  ServerSessionManager MakeManager() {
    return ServerSessionManager{{
        .authenticator = opcua::MakeCoroutineAuthenticator(
            [](opcua::LocalizedText, opcua::LocalizedText)
                -> opcua::Awaitable<
                    opcua::StatusOr<opcua::AuthenticationResult>> {
              co_return opcua::AuthenticationResult{
                  .user_id = opcua::NodeId{42, 4}, .multi_sessions = false};
            }),
        .on_session_removed =
            [this](const opcua::NodeId& token) { removed_.push_back(token); },
        .now = [this] { return now_; },
        .min_timeout = opcua::Duration::FromSeconds(10),
    }};
  }

  // CreateSession + ActivateSession as the single-session user, returning the
  // activation status and the token the session was given.
  struct Logon {
    opcua::Status status;
    opcua::NodeId authentication_token;
  };

  Logon LogOn(ServerSessionManager& manager) {
    const auto created =
        opcua::WaitAwaitable(executor_, manager.CreateSession({}));
    EXPECT_EQ(created.status.code(), opcua::StatusCode::Good);
    const auto activated = opcua::WaitAwaitable(
        executor_, manager.ActivateSession({
                       .session_id = created.session_id,
                       .authentication_token = created.authentication_token,
                       .user_name = opcua::LocalizedText{u"operator"},
                       .password = opcua::LocalizedText{u"secret"},
                   }));
    return {activated.status, created.authentication_token};
  }
};

TEST_F(ServerSessionManagerSingleSessionTest,
       RefusesASecondSessionWhileTheFirstIsStillServed) {
  auto manager = MakeManager();

  const auto first = LogOn(manager);
  ASSERT_EQ(first.status.code(), opcua::StatusCode::Good);

  const auto second = LogOn(manager);
  EXPECT_EQ(second.status.code(), opcua::StatusCode::Bad_UserIsAlreadyLoggedOn);
  // The refusal leaves the live session untouched.
  EXPECT_TRUE(manager.FindSession(first.authentication_token).has_value());
}

TEST_F(ServerSessionManagerSingleSessionTest,
       AdmitsTheUserAgainOnceTheirTransportIsGone) {
  auto manager = MakeManager();

  const auto first = LogOn(manager);
  ASSERT_EQ(first.status.code(), opcua::StatusCode::Good);

  // The client vanished without a CloseSession — a closed browser tab, a
  // killed process, a dropped link. The session survives (it is still
  // resumable) but nothing is serving it.
  manager.DetachSession(first.authentication_token);

  // A fresh logon must not be told the user is already logged on: the only
  // thing in the way is an unreachable leftover, which is evicted for it.
  const auto second = LogOn(manager);
  EXPECT_EQ(second.status.code(), opcua::StatusCode::Good);
  EXPECT_FALSE(manager.FindSession(first.authentication_token).has_value());
  EXPECT_TRUE(manager.FindSession(second.authentication_token).has_value());
  EXPECT_EQ(removed_, std::vector{first.authentication_token});
}

TEST_F(ServerSessionManagerSingleSessionTest,
       ReportsEverySessionItDropsToTheOwner) {
  auto manager = MakeManager();

  // Eviction of a detached leftover.
  const auto evicted = LogOn(manager);
  ASSERT_EQ(evicted.status.code(), opcua::StatusCode::Good);
  manager.DetachSession(evicted.authentication_token);
  const auto live = LogOn(manager);
  ASSERT_EQ(live.status.code(), opcua::StatusCode::Good);
  EXPECT_EQ(removed_, std::vector{evicted.authentication_token});

  // An explicit close.
  removed_.clear();
  ASSERT_EQ(
      manager.CloseSession({.authentication_token = live.authentication_token})
          .status.code(),
      opcua::StatusCode::Good);
  EXPECT_EQ(removed_, std::vector{live.authentication_token});

  // Expiry. Pruning is lazy, so a CreateSession drives it.
  removed_.clear();
  const auto expiring = LogOn(manager);
  ASSERT_EQ(expiring.status.code(), opcua::StatusCode::Good);
  now_ = now_ + opcua::Duration::FromHours(2);
  opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  EXPECT_EQ(removed_, std::vector{expiring.authentication_token});
}

// A Service request restarts the session's timeout; only a client that goes
// quiet for the whole of it loses the session. OPC UA Part 4 §5.7.2
// CreateSession, https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2
//
// The timeout used to run from ActivateSession alone, so a client that kept
// reading and publishing was expired anyway, and deleted by whichever session
// was created next: the demo's web client lost its session minutes after
// logon. TouchSession is what the runtime calls for every request.
TEST_F(ServerSessionManagerSingleSessionTest,
       AServiceRequestKeepsTheSessionAlivePastItsTimeout) {
  auto manager = MakeManager();
  const auto live = LogOn(manager);
  ASSERT_EQ(live.status.code(), opcua::StatusCode::Good);
  // CreateSession({}) asks for no timeout, so the session has the default.
  const opcua::Duration timeout = ServerSessionManagerContext{}.default_timeout;

  now_ = now_ + timeout - opcua::Duration::FromMinutes(1);
  manager.TouchSession(live.authentication_token);
  now_ = now_ + timeout - opcua::Duration::FromMinutes(1);
  // Past the timeout counted from activation, within it counted from the
  // request. Pruning is lazy, so a CreateSession drives it.
  opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  EXPECT_TRUE(removed_.empty());
  EXPECT_TRUE(manager.FindSession(live.authentication_token).has_value());

  // Quiet for a whole timeout after the last request: now it goes.
  now_ = now_ + opcua::Duration::FromMinutes(2);
  opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  EXPECT_FALSE(manager.FindSession(live.authentication_token).has_value());
}

TEST_F(ServerSessionManagerTest, CarriesPeerIntoServiceContextAndAudit) {
  std::vector<opcua::SessionAuditEvent> audits;
  ServerSessionManager manager{{
      .authenticator = opcua::MakeCoroutineAuthenticator(
          [](opcua::LocalizedText, opcua::LocalizedText)
              -> opcua::Awaitable<
                  opcua::StatusOr<opcua::AuthenticationResult>> {
            co_return opcua::AuthenticationResult{
                .user_id = opcua::NodeId{42, 4}, .multi_sessions = true};
          }),
      .on_audit_event =
          [&audits](const opcua::SessionAuditEvent& e) { audits.push_back(e); },
      .now = [this] { return now_; },
      .min_timeout = opcua::Duration::FromSeconds(10),
  }};

  const auto created = opcua::WaitAwaitable(
      executor_, manager.CreateSession({.peer = "203.0.113.7:49152"}));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);

  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .password = opcua::LocalizedText{u"secret"},
                     .peer = "203.0.113.7:49152",
                 }));
  ASSERT_EQ(activated.status.code(), opcua::StatusCode::Good);
  EXPECT_EQ(activated.service_context.peer(), "203.0.113.7:49152");
  ASSERT_EQ(audits.size(), 1u);
  EXPECT_EQ(audits[0].peer, "203.0.113.7:49152");

  // A resume from another connection refreshes the recorded peer while
  // keeping the session identity.
  manager.DetachSession(created.authentication_token);
  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .peer = "198.51.100.9:50000",
                 }));
  ASSERT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  EXPECT_TRUE(resumed.resumed);
  EXPECT_EQ(resumed.service_context.peer(), "198.51.100.9:50000");
  EXPECT_EQ(resumed.service_context.user_id(), opcua::NodeId(42, 4));
}

TEST_F(ServerSessionManagerTest, RejectsPasswordTokenOnUnsecuredChannel) {
  ServerSessionManager manager{{
      .authenticator = opcua::MakeCoroutineAuthenticator(
          [](opcua::LocalizedText, opcua::LocalizedText)
              -> opcua::Awaitable<
                  opcua::StatusOr<opcua::AuthenticationResult>> {
            ADD_FAILURE() << "authenticator must not run for a rejected token";
            co_return opcua::AuthenticationResult{};
          }),
      .require_encryption_for_password = true,
      .now = [this] { return now_; },
      .min_timeout = opcua::Duration::FromSeconds(10),
  }};

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);

  // A UserName token whose password would travel in the clear (unsecured
  // channel, unencrypted token) must be rejected before authentication.
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .password = opcua::LocalizedText{u"secret"},
                     .channel_secure = false,
                 }));
  EXPECT_EQ(activated.status.code(),
            opcua::StatusCode::Bad_IdentityTokenRejected);
}

TEST_F(ServerSessionManagerTest, AllowsAnonymousWhenEncryptionRequired) {
  ServerSessionManager manager{{
      .authenticator = opcua::MakeCoroutineAuthenticator(
          [](opcua::LocalizedText, opcua::LocalizedText)
              -> opcua::Awaitable<
                  opcua::StatusOr<opcua::AuthenticationResult>> {
            co_return opcua::AuthenticationResult{};
          }),
      .require_encryption_for_password = true,
      .now = [this] { return now_; },
      .min_timeout = opcua::Duration::FromSeconds(10),
  }};

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);

  // The password-encryption requirement only gates UserName tokens; an
  // anonymous activation on an unsecured channel is still allowed.
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .allow_anonymous = true,
                     .channel_secure = false,
                 }));
  EXPECT_EQ(activated.status.code(), opcua::StatusCode::Good);
}

TEST_F(ServerSessionManagerTest, EmitsAuditEventOnActivationSuccess) {
  std::vector<opcua::SessionAuditEvent> audits;
  ServerSessionManager manager{{
      .authenticator = opcua::MakeCoroutineAuthenticator(
          [](opcua::LocalizedText, opcua::LocalizedText)
              -> opcua::Awaitable<
                  opcua::StatusOr<opcua::AuthenticationResult>> {
            co_return opcua::AuthenticationResult{
                .user_id = opcua::NodeId{42, 4}, .multi_sessions = true};
          }),
      .on_audit_event =
          [&audits](const opcua::SessionAuditEvent& e) { audits.push_back(e); },
      .now = [this] { return now_; },
      .min_timeout = opcua::Duration::FromSeconds(10),
  }};

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .password = opcua::LocalizedText{u"secret"},
                 }));
  ASSERT_EQ(activated.status.code(), opcua::StatusCode::Good);
  ASSERT_EQ(audits.size(), 1u);
  EXPECT_EQ(audits[0].kind, opcua::SessionAuditKind::kActivateSuccess);
  EXPECT_EQ(audits[0].user_id, opcua::NodeId(42, 4));
}

TEST_F(ServerSessionManagerTest, EmitsAuditEventOnAuthFailure) {
  std::vector<opcua::SessionAuditEvent> audits;
  ServerSessionManager manager{{
      .authenticator = opcua::MakeCoroutineAuthenticator(
          [](opcua::LocalizedText, opcua::LocalizedText)
              -> opcua::Awaitable<
                  opcua::StatusOr<opcua::AuthenticationResult>> {
            co_return opcua::Status{
                opcua::StatusCode::Bad_IdentityTokenRejected};
          }),
      .on_audit_event =
          [&audits](const opcua::SessionAuditEvent& e) { audits.push_back(e); },
      .now = [this] { return now_; },
      .min_timeout = opcua::Duration::FromSeconds(10),
  }};

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .password = opcua::LocalizedText{u"wrong"},
                 }));
  EXPECT_EQ(activated.status.code(),
            opcua::StatusCode::Bad_IdentityTokenRejected);
  ASSERT_EQ(audits.size(), 1u);
  EXPECT_EQ(audits[0].kind, opcua::SessionAuditKind::kActivateFailure);
}

// --- Secured session (Basic256Sha256) tests --------------------------------

class ServerSessionManagerSecureTest : public ServerSessionManagerTest {
 protected:
  const opcua::ByteString server_certificate_{'S', 'R', 'V', 'C',
                                              'E', 'R', 'T'};

  ServerSessionManager MakeSecureManager() {
    return ServerSessionManager{{
        .authenticator = opcua::MakeCoroutineAuthenticator(
            [](opcua::LocalizedText, opcua::LocalizedText)
                -> opcua::Awaitable<
                    opcua::StatusOr<opcua::AuthenticationResult>> {
              co_return opcua::AuthenticationResult{.user_id =
                                                        opcua::NodeId{42, 4}};
            }),
        .server_certificate = server_certificate_,
        .now = [this] { return now_; },
        .min_timeout = opcua::Duration::FromSeconds(10),
    }};
  }
};

TEST_F(ServerSessionManagerSecureTest, AcceptsValidClientSignature) {
  auto manager = MakeSecureManager();
  const auto client = GenerateClientIdentity();

  const auto created = opcua::WaitAwaitable(
      executor_, manager.CreateSession({
                     .client_certificate = client.certificate_der,
                     .channel_secure = true,
                     .channel_certificate = client.certificate_der,
                 }));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);
  EXPECT_EQ(created.server_certificate, server_certificate_);
  EXPECT_EQ(created.server_nonce.size(), 32u);

  const auto signature = SignActivation(
      client.private_key, created.server_certificate, created.server_nonce);
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .allow_anonymous = true,
                     .client_signature_algorithm =
                         "http://www.w3.org/2001/04/xmldsig-more#rsa-sha256",
                     .client_signature = signature,
                 }));
  EXPECT_EQ(activated.status.code(), opcua::StatusCode::Good);
}

TEST_F(ServerSessionManagerSecureTest, RejectsMissingClientSignature) {
  auto manager = MakeSecureManager();
  const auto client = GenerateClientIdentity();

  const auto created = opcua::WaitAwaitable(
      executor_, manager.CreateSession({
                     .client_certificate = client.certificate_der,
                     .channel_secure = true,
                     .channel_certificate = client.certificate_der,
                 }));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);

  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .allow_anonymous = true,
                 }));
  EXPECT_EQ(activated.status.code(),
            opcua::StatusCode::Bad_ApplicationSignatureInvalid);
}

TEST_F(ServerSessionManagerSecureTest, RejectsSignatureOverWrongData) {
  auto manager = MakeSecureManager();
  const auto client = GenerateClientIdentity();

  const auto created = opcua::WaitAwaitable(
      executor_, manager.CreateSession({
                     .client_certificate = client.certificate_der,
                     .channel_secure = true,
                     .channel_certificate = client.certificate_der,
                 }));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);

  // Sign over a different nonce than the one bound to the session.
  const auto signature = SignActivation(
      client.private_key, created.server_certificate, opcua::ByteString(32, 0));
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .allow_anonymous = true,
                     .client_signature = signature,
                 }));
  EXPECT_EQ(activated.status.code(),
            opcua::StatusCode::Bad_ApplicationSignatureInvalid);
}

TEST_F(ServerSessionManagerSecureTest,
       RejectsCreateSessionCertificateMismatch) {
  auto manager = MakeSecureManager();
  const auto client = GenerateClientIdentity();
  const auto other = GenerateClientIdentity();

  // Body certificate differs from the SecureChannel certificate.
  const auto created = opcua::WaitAwaitable(
      executor_, manager.CreateSession({
                     .client_certificate = client.certificate_der,
                     .channel_secure = true,
                     .channel_certificate = other.certificate_der,
                 }));
  EXPECT_EQ(created.status.code(),
            opcua::StatusCode::Bad_ApplicationSignatureInvalid);
}

// Builds a manager that signs with `server_key`, the way the server runtime
// wires its certificate's private key.
ServerSessionManager MakeSigningManager(
    const opcua::ByteString& server_certificate_der,
    std::shared_ptr<binary::crypto::PrivateKey> server_key,
    std::function<opcua::DateTime()> now) {
  return ServerSessionManager{{
      .server_certificate = server_certificate_der,
      .sign_with_server_key =
          [server_key =
               std::move(server_key)](std::span<const std::uint8_t> data) {
            return binary::crypto::RsaPkcs1Sha256Sign(*server_key, data);
          },
      .now = std::move(now),
      .min_timeout = opcua::Duration::FromSeconds(10),
  }};
}

// OPC UA Part 4 §5.7.2 CreateSession serverSignature, computed by the legacy
// method of §6.1.8 (Table 102): the server signs
// (clientCertificate || clientNonce),
// https://reference.opcfoundation.org/Core/Part4/v105/docs/6.1.8
TEST_F(ServerSessionManagerTest, SignsTheClientCertificateAndNonce) {
  auto server = GenerateClientIdentity();
  const auto server_certificate = server.certificate_der;
  auto manager =
      MakeSigningManager(server_certificate,
                         std::make_shared<binary::crypto::PrivateKey>(
                             std::move(server.private_key)),
                         [this] { return now_; });
  const auto client = GenerateClientIdentity();
  const opcua::ByteString client_nonce(32, 'n');

  const auto created = opcua::WaitAwaitable(
      executor_, manager.CreateSession({
                     .client_certificate = client.certificate_der,
                     .client_nonce = client_nonce,
                     .channel_secure = true,
                     .channel_certificate = client.certificate_der,
                 }));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);
  EXPECT_EQ(created.server_signature_algorithm,
            "http://www.w3.org/2001/04/xmldsig-more#rsa-sha256");

  auto certificate =
      binary::crypto::LoadDerCertificate(ByteSpan(server_certificate));
  ASSERT_TRUE(certificate.ok());
  auto public_key = binary::crypto::CertificatePublicKey(*certificate);
  ASSERT_TRUE(public_key.ok());
  opcua::ByteString signed_data = client.certificate_der;
  signed_data.insert(signed_data.end(), client_nonce.begin(),
                     client_nonce.end());
  EXPECT_TRUE(binary::crypto::RsaPkcs1Sha256Verify(
      *public_key, ByteSpan(signed_data), ByteSpan(created.server_signature)));
  // Not over the server's own certificate and nonce, the ActivateSession
  // direction.
  opcua::ByteString reversed = server_certificate;
  reversed.insert(reversed.end(), created.server_nonce.begin(),
                  created.server_nonce.end());
  EXPECT_FALSE(binary::crypto::RsaPkcs1Sha256Verify(
      *public_key, ByteSpan(reversed), ByteSpan(created.server_signature)));
}

// "The Signature is not generated if the SecurityMode is None" (OPC UA Part 4
// §5.7.2 CreateSession,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2).
TEST_F(ServerSessionManagerTest, LeavesTheSignatureEmptyOnAnUnsecuredChannel) {
  auto server = GenerateClientIdentity();
  auto manager =
      MakeSigningManager(server.certificate_der,
                         std::make_shared<binary::crypto::PrivateKey>(
                             std::move(server.private_key)),
                         [this] { return now_; });

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);
  EXPECT_TRUE(created.server_signature_algorithm.empty());
  EXPECT_TRUE(created.server_signature.empty());
}

TEST_F(ServerSessionManagerTest, DecryptsEncryptedUserNameToken) {
  auto server = GenerateClientIdentity();
  auto server_key = std::make_shared<binary::crypto::PrivateKey>(
      std::move(server.private_key));
  auto server_cert =
      binary::crypto::LoadDerCertificate(ByteSpan(server.certificate_der));
  ASSERT_TRUE(server_cert.ok());
  auto server_pub = binary::crypto::CertificatePublicKey(*server_cert);
  ASSERT_TRUE(server_pub.ok());

  auto manager = MakeTokenDecryptingManager(server.certificate_der, server_key,
                                            [this] { return now_; });

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);

  const auto encrypted =
      EncryptUserToken(*server_pub, "secret", created.server_nonce);
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .encrypted_password = encrypted,
                     .password_encryption_algorithm =
                         "http://www.w3.org/2001/04/xmlenc#rsa-oaep",
                 }));
  EXPECT_EQ(activated.status.code(), opcua::StatusCode::Good);
  ASSERT_TRUE(activated.authentication_result.has_value());
  EXPECT_EQ(activated.authentication_result->user_id, opcua::NodeId(7, 4));
}

TEST_F(ServerSessionManagerTest, RejectsEncryptedUserNameTokenWithWrongNonce) {
  auto server = GenerateClientIdentity();
  auto server_key = std::make_shared<binary::crypto::PrivateKey>(
      std::move(server.private_key));
  auto server_cert =
      binary::crypto::LoadDerCertificate(ByteSpan(server.certificate_der));
  ASSERT_TRUE(server_cert.ok());
  auto server_pub = binary::crypto::CertificatePublicKey(*server_cert);
  ASSERT_TRUE(server_pub.ok());

  auto manager = MakeTokenDecryptingManager(server.certificate_der, server_key,
                                            [this] { return now_; });

  const auto created =
      opcua::WaitAwaitable(executor_, manager.CreateSession({}));
  ASSERT_EQ(created.status.code(), opcua::StatusCode::Good);

  // Encrypt over a nonce that does not match the session nonce.
  const auto encrypted =
      EncryptUserToken(*server_pub, "secret", opcua::ByteString(32, 0));
  const auto activated = opcua::WaitAwaitable(
      executor_, manager.ActivateSession({
                     .session_id = created.session_id,
                     .authentication_token = created.authentication_token,
                     .user_name = opcua::LocalizedText{u"operator"},
                     .encrypted_password = encrypted,
                     .password_encryption_algorithm =
                         "http://www.w3.org/2001/04/xmlenc#rsa-oaep",
                 }));
  EXPECT_EQ(activated.status.code(),
            opcua::StatusCode::Bad_IdentityTokenRejected);
}

// A change of user on a live Session (OPC UA Part 4 §5.7.3 ActivateSession,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3) is refused
// with Bad_IdentityChangeNotSupported (§5.7.3.3): this server does not
// re-evaluate the session's subscriptions under a new user, so it must not
// accept one. Re-activating with the same identity still resumes.
class ServerSessionManagerIdentityChangeTest : public ServerSessionManagerTest {
 protected:
  // Two accounts: "admin" (user 1) and "operator" (user 2).
  ServerSessionManager MakeTwoUserManager() {
    return ServerSessionManager{{
        .authenticator = opcua::MakeCoroutineAuthenticator(
            [](opcua::LocalizedText user_name, opcua::LocalizedText password)
                -> opcua::Awaitable<
                    opcua::StatusOr<opcua::AuthenticationResult>> {
              if (password != opcua::LocalizedText{u"secret"}) {
                co_return opcua::Status{
                    opcua::StatusCode::Bad_UserAccessDenied};
              }
              if (user_name == opcua::LocalizedText{u"admin"}) {
                co_return opcua::AuthenticationResult{
                    .user_id = opcua::NodeId{1, 4}, .multi_sessions = true};
              }
              if (user_name == opcua::LocalizedText{u"operator"}) {
                co_return opcua::AuthenticationResult{
                    .user_id = opcua::NodeId{2, 4}, .multi_sessions = true};
              }
              co_return opcua::Status{opcua::StatusCode::Bad_UserAccessDenied};
            }),
        .on_audit_event =
            [this](const opcua::SessionAuditEvent& e) { audits_.push_back(e); },
        .now = [this] { return now_; },
        .min_timeout = opcua::Duration::FromSeconds(10),
    }};
  }

  // Creates a session and activates it as `user_name` (anonymous when null).
  opcua::CreateSessionResponse CreateActivated(
      ServerSessionManager& manager,
      std::optional<std::u16string> user_name) {
    auto created = opcua::WaitAwaitable(executor_, manager.CreateSession({}));
    EXPECT_EQ(created.status.code(), opcua::StatusCode::Good);
    const auto activated = opcua::WaitAwaitable(
        executor_,
        manager.ActivateSession(Activation(created, std::move(user_name))));
    EXPECT_EQ(activated.status.code(), opcua::StatusCode::Good);
    EXPECT_FALSE(activated.resumed);
    return created;
  }

  static opcua::ActivateSessionRequest Activation(
      const opcua::CreateSessionResponse& created,
      std::optional<std::u16string> user_name) {
    opcua::ActivateSessionRequest request{
        .session_id = created.session_id,
        .authentication_token = created.authentication_token,
    };
    if (user_name.has_value()) {
      request.user_name = opcua::LocalizedText{std::move(*user_name)};
      request.password = opcua::LocalizedText{u"secret"};
    } else {
      request.allow_anonymous = true;
    }
    return request;
  }

  std::vector<opcua::SessionAuditEvent> audits_;
};

TEST_F(ServerSessionManagerIdentityChangeTest,
       ReactivatingAsAnotherUserIsRefusedAndKeepsTheSession) {
  auto manager = MakeTwoUserManager();
  const auto created = CreateActivated(manager, u"admin");
  audits_.clear();

  const auto changed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession(Activation(created, u"operator")));

  EXPECT_EQ(changed.status.code(),
            opcua::StatusCode::Bad_IdentityChangeNotSupported);
  // The refusal leaves the session exactly as it was: still the admin's, and
  // still usable by the client that holds it.
  const auto session = manager.FindSession(created.authentication_token);
  ASSERT_TRUE(session.has_value());
  EXPECT_TRUE(session->activated);
  ASSERT_TRUE(session->authentication_result.has_value());
  EXPECT_EQ(session->authentication_result->user_id, opcua::NodeId(1, 4));
  EXPECT_EQ(session->service_context.user_id(), opcua::NodeId(1, 4));
  // And it is audited as a failed activation of the admin's session.
  ASSERT_EQ(audits_.size(), 1u);
  EXPECT_EQ(audits_[0].kind, opcua::SessionAuditKind::kActivateFailure);
  EXPECT_EQ(audits_[0].status.code(),
            opcua::StatusCode::Bad_IdentityChangeNotSupported);
  EXPECT_EQ(audits_[0].user_id, opcua::NodeId(1, 4));

  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession(Activation(created, u"admin")));
  EXPECT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  EXPECT_TRUE(resumed.resumed);
}

TEST_F(ServerSessionManagerIdentityChangeTest,
       ReactivatingWithTheSameUserResumes) {
  auto manager = MakeTwoUserManager();
  const auto created = CreateActivated(manager, u"operator");
  manager.DetachSession(created.authentication_token);

  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession(Activation(created, u"operator")));

  EXPECT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  EXPECT_TRUE(resumed.resumed);
  EXPECT_EQ(resumed.service_context.user_id(), opcua::NodeId(2, 4));
}

TEST_F(ServerSessionManagerIdentityChangeTest,
       ReactivatingANamedSessionAsAnonymousIsRefused) {
  auto manager = MakeTwoUserManager();
  const auto created = CreateActivated(manager, u"admin");

  const auto changed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession(Activation(created, std::nullopt)));

  EXPECT_EQ(changed.status.code(),
            opcua::StatusCode::Bad_IdentityChangeNotSupported);
  const auto session = manager.FindSession(created.authentication_token);
  ASSERT_TRUE(session.has_value());
  EXPECT_EQ(session->service_context.user_id(), opcua::NodeId(1, 4));
}

TEST_F(ServerSessionManagerIdentityChangeTest,
       ReactivatingAnAnonymousSessionAsAUserIsRefused) {
  auto manager = MakeTwoUserManager();
  const auto created = CreateActivated(manager, std::nullopt);

  const auto changed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession(Activation(created, u"admin")));

  EXPECT_EQ(changed.status.code(),
            opcua::StatusCode::Bad_IdentityChangeNotSupported);
  const auto session = manager.FindSession(created.authentication_token);
  ASSERT_TRUE(session.has_value());
  EXPECT_FALSE(session->authentication_result.has_value());
  EXPECT_TRUE(session->service_context.user_id().is_null());

  const auto resumed = opcua::WaitAwaitable(
      executor_, manager.ActivateSession(Activation(created, std::nullopt)));
  EXPECT_EQ(resumed.status.code(), opcua::StatusCode::Good);
  EXPECT_TRUE(resumed.resumed);
}

}  // namespace
}  // namespace opcua
