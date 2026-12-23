#include "config.h"

#include <libnetq/Library.h>
#include <libnetq/fs/Path.h>
#include <libnetq/ErrorCode.h>
#include <libnetq/http/HttpHeader.h>
#include <libnetq/http/HttpMethod.h>
#include <libnetq/http/HttpStatus.h>
#include <libnetq/http/HttpRequest.h>
#include <libnetq/http/MediaType.h>
#include <libnetq/Module.h>
#include <libnetq/Malloc.h>
#include <libnetq/Mutex.h>
#include <libnetq/ByteBuffer.h>
#include <libnetq/Base64.h>
#include <libnetq/JSON.h>
#include <libnetq/Poll.h>
#include <libnetq/String.h>
#include <libnetq/Time.h>
#include <libnetq/UUID.h>
#include <libnetq/net/GetAddrInfo.h>
#include <libnetq/net/EndPoint.h>
#include <libnetq/net/SocketHandle.h>
#include <libnetq/string/String.h>
#include <libnetq/string/Sprintf.h>
#include <libnetq/string/Strtox.h>
#include <libnetq/web/WebRequest.h>
#include <libnetq/web/WebResponse.h>
#include <libnetq/web/WebServer.h>
#include <libnetq/web/WebManifest.h>

#include <libssh2.h>

/* Largest JSON body accepted on the endpoint (a pasted private key fits easily). */
#define SMAPSTRACK_REQUEST_BODY_MAX (64 * 1024)

/* Largest remote command output read back; /proc/<pid>/smaps of a big process is a few MB. */
#define SMAPSTRACK_OUTPUT_MAX (64 * 1024 * 1024)

#define SMAPSTRACK_SESSIONS_MAX 16
#define SMAPSTRACK_SESSION_IDLE_MS (15 * 60 * 1000)
#define SMAPSTRACK_CONNECT_TIMEOUT_MS (10 * 1000)
#define SMAPSTRACK_SSH_TIMEOUT_MS (20 * 1000)

typedef struct WebSmapstrackExecutor WebSmapstrackExecutor;
struct WebSmapstrackExecutor {
  NQWebExecutor executor;
  NQWebManifestListeners manifestListeners;
  struct NQWebRequestListener apiListener;
};

/* ------------------------------------------------------------ SSH sessions */

/*
 * One authenticated SSH connection, addressed by the client through `id`.
 * libssh2 sessions are not thread-safe and civetweb answers requests on a
 * pool of threads, so every use of `ssh` happens under `lock`. `refs` and
 * `closed` are guarded by s_sessionsLock instead: a session removed from the
 * table is only destroyed once the last request still holding it lets go.
 */
typedef struct SshSession SshSession;
struct SshSession {
  NQUUIDBuffer id;
  NQMutex lock;
  int refs;
  bool closed;
  NQTimeMs lastUsed;

  NQSocketHandle socket;
  LIBSSH2_SESSION* ssh;

  /* Answer for keyboard-interactive prompts, set only while authenticating. */
  const char* kbdintPassword;
};

static NQ_MUTEX_DEFINE(s_sessionsLock);
static SshSession* s_sessions[SMAPSTRACK_SESSIONS_MAX];

/* libssh2 allocates through libnetq, so its buffers show up in the same accounting. */
static LIBSSH2_ALLOC_FUNC(sshAlloc)
{
  NQ_UNUSED_PARAM(abstract);
  return NQMalloc(count);
}

static LIBSSH2_REALLOC_FUNC(sshRealloc)
{
  NQ_UNUSED_PARAM(abstract);
  return NQRealloc(ptr, count);
}

static LIBSSH2_FREE_FUNC(sshFree)
{
  NQ_UNUSED_PARAM(abstract);
  NQFree(ptr);
}

/* Answers every keyboard-interactive prompt with the password ("Password:" is the usual one). */
static LIBSSH2_USERAUTH_KBDINT_RESPONSE_FUNC(sshKbdintResponse)
{
  NQ_UNUSED_PARAM(name);
  NQ_UNUSED_PARAM(name_len);
  NQ_UNUSED_PARAM(instruction);
  NQ_UNUSED_PARAM(instruction_len);
  NQ_UNUSED_PARAM(prompts);

  SshSession* session = (SshSession*)*abstract;
  const char* password = session->kbdintPassword != NULL ? session->kbdintPassword : "";

  for (int i = 0; i < num_prompts; ++i) {
    /* Released by libssh2 through sshFree. */
    responses[i].text = NQCStrDuplicate(password);
    responses[i].length = responses[i].text != NULL ? (unsigned int)NQStrlen(password) : 0;
  }
}

static void sessionDestroy(SshSession* session)
{
  if (session->ssh != NULL) {
    libssh2_session_disconnect(session->ssh, "smapstrack: session closed");
    libssh2_session_free(session->ssh);
  }
  NQSocketClose(session->socket);
  NQMutex_finalize(&session->lock);
  NQFree(session);
}

/* Looks a session up by id and takes a reference on it; NULL when unknown or closed. */
static SshSession* sessionAcquire(const char* id)
{
  SshSession* found = NULL;

  NQMutex_lock(&s_sessionsLock);
  for (size_t i = 0; i < SMAPSTRACK_SESSIONS_MAX; ++i) {
    SshSession* session = s_sessions[i];
    if (session != NULL && NQStrcmp(session->id, id) == 0) {
      session->refs++;
      session->lastUsed = NQGetTimeMs();
      found = session;
      break;
    }
  }
  NQMutex_unlock(&s_sessionsLock);

  return found;
}

static void sessionRelease(SshSession* session)
{
  NQMutex_lock(&s_sessionsLock);
  bool destroy = --session->refs == 0 && session->closed;
  NQMutex_unlock(&s_sessionsLock);

  if (destroy)
    sessionDestroy(session);
}

/* Drops the table's hold on `session`; the caller still owns its own reference. */
static void sessionClose(SshSession* session)
{
  NQMutex_lock(&s_sessionsLock);
  for (size_t i = 0; i < SMAPSTRACK_SESSIONS_MAX; ++i) {
    if (s_sessions[i] == session) {
      s_sessions[i] = NULL;
      session->closed = true;
      session->refs--;
      break;
    }
  }
  NQMutex_unlock(&s_sessionsLock);
}

/* Inserts `session` (one reference, the table's) into a free slot. */
static bool sessionInsert(SshSession* session)
{
  bool inserted = false;

  NQMutex_lock(&s_sessionsLock);
  for (size_t i = 0; i < SMAPSTRACK_SESSIONS_MAX; ++i) {
    if (s_sessions[i] == NULL) {
      s_sessions[i] = session;
      session->refs = 1;
      session->lastUsed = NQGetTimeMs();
      inserted = true;
      break;
    }
  }
  NQMutex_unlock(&s_sessionsLock);

  return inserted;
}

/*
 * Closes sessions nobody has used for SMAPSTRACK_SESSION_IDLE_MS — a browser
 * tab that went away without disconnecting. With `all`, closes every session
 * regardless (module shutdown).
 */
static void sessionsReap(bool all)
{
  SshSession* reaped[SMAPSTRACK_SESSIONS_MAX];
  size_t count = 0;
  NQTimeMs now = NQGetTimeMs();

  NQMutex_lock(&s_sessionsLock);
  for (size_t i = 0; i < SMAPSTRACK_SESSIONS_MAX; ++i) {
    SshSession* session = s_sessions[i];
    if (session == NULL)
      continue;
    if (!all && (session->refs > 1 || now - session->lastUsed < SMAPSTRACK_SESSION_IDLE_MS))
      continue;
    s_sessions[i] = NULL;
    session->closed = true;
    if (--session->refs == 0)
      reaped[count++] = session;
  }
  NQMutex_unlock(&s_sessionsLock);

  for (size_t i = 0; i < count; ++i)
    sessionDestroy(reaped[i]);
}

/* ------------------------------------------------------------ SSH plumbing */

static void sshErrorMessage(LIBSSH2_SESSION* ssh, const char* what, char* error, size_t errorSize)
{
  char* message = NULL;
  int code = libssh2_session_last_error(ssh, &message, NULL, 0);
  if (code == LIBSSH2_ERROR_TIMEOUT)
    NQSnprintf(error, errorSize, "%s: timed out", what);
  else if (message != NULL && message[0] != '\0')
    NQSnprintf(error, errorSize, "%s: %s", what, message);
  else
    NQSnprintf(error, errorSize, "%s failed (libssh2 error %d)", what, code);
}

/*
 * Resolves `host`, an IPv4 address or a name, to its first IPv4 address. A name
 * lookup blocks and is not bounded by SMAPSTRACK_CONNECT_TIMEOUT_MS.
 */
static bool resolveHost(const char* host, uint16_t port, NQIPv4EndPoint* result, char* error, size_t errorSize)
{
  NQAddrInfo hints = {
    .family = NQ_AF_INET,
    .socktype = NQ_SOCK_STREAM,
    .protocol = NQ_IPPROTO_TCP,
  };
  NQAddrInfo* list = NULL;
  int ret = NQGetAddrInfo(host, NULL, &hints, &list);
  if (ret != 0) {
    NQSnprintf(error, errorSize, "Could not resolve %s: %s", host, NQGaiStrError(ret));
    return false;
  }
  NQIPv4EndPoint_init(result, &list->address.ip4ep.address, port);
  NQFreeAddrInfo(list);
  return true;
}

/* TCP connect bounded by SMAPSTRACK_CONNECT_TIMEOUT_MS, leaving the socket blocking again. */
static int socketConnect(const NQIPv4EndPoint* ep, NQSocketHandle* result, char* error, size_t errorSize)
{
  NQSocketHandle sock;
  int ret = NQSocketOpen(NQ_AF_INET, NQ_SOCK_STREAM, NQ_IPPROTO_TCP, &sock);
  if (ret != 0) {
    NQSnprintf(error, errorSize, "Could not open a socket: %s", strerror(-ret));
    return ret;
  }

  NQSocketSetNonBlocking(sock, true);
  ret = NQSocketConnect4(sock, ep);
  if (ret == -NQ_EINPROGRESS) {
    NQPollSocket poll = { .socket = sock, .events = NQ_POLLOUT, .revents = 0 };
    ret = NQPollWait(&poll, 1, SMAPSTRACK_CONNECT_TIMEOUT_MS);
    if (ret == 0) {
      ret = -NQ_ETIMEDOUT;
    } else if (ret > 0) {
      int soError = 0;
      ret = NQSocketGetOptInt(sock, NQ_SOL_SOCKET, NQ_SO_ERROR, &soError);
      if (ret == 0 && soError != 0)
        ret = -soError;
    }
  }
  if (ret != 0) {
    NQSnprintf(error, errorSize, "Could not connect: %s", strerror(-ret));
    NQSocketClose(sock);
    return ret;
  }
  NQSocketSetNonBlocking(sock, false);

  *result = sock;
  return 0;
}

static const char* hostKeyTypeName(int type)
{
  switch (type) {
  case LIBSSH2_HOSTKEY_TYPE_RSA:
    return "ssh-rsa";
  case LIBSSH2_HOSTKEY_TYPE_DSS:
    return "ssh-dss";
  case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
    return "ecdsa-sha2-nistp256";
  case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
    return "ecdsa-sha2-nistp384";
  case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
    return "ecdsa-sha2-nistp521";
  case LIBSSH2_HOSTKEY_TYPE_ED25519:
    return "ssh-ed25519";
  default:
    return "unknown";
  }
}

/* "SHA256:<unpadded base64>", the way `ssh-keygen -l` prints it. */
static void hostKeyFingerprint(LIBSSH2_SESSION* ssh, char* buffer, size_t size)
{
  const char* hash = libssh2_hostkey_hash(ssh, LIBSSH2_HOSTKEY_HASH_SHA256);
  if (hash == NULL || size < 8) {
    NQSnprintf(buffer, size, "unknown");
    return;
  }
  NQMemcpy(buffer, "SHA256:", 7);
  int len = NQBase64EncodeEx(hash, 32, buffer + 7, size - 7, NQ_BASE64_NONPAD);
  buffer[len > 0 ? 7 + (size_t)len : 7] = '\0';
}

typedef struct ConnectParams ConnectParams;
struct ConnectParams {
  const char* host;
  uint16_t port;
  const char* user;
  const char* password;
  const char* privateKey;
  const char* passphrase;
};

/*
 * Authenticates with the private key when one is given, otherwise with the
 * password — first as "password", then as "keyboard-interactive" for servers
 * that only offer the latter (PAM setups, mostly). Returns the method used.
 */
static const char* sshAuthenticate(SshSession* session, const ConnectParams* params, char* error, size_t errorSize)
{
  LIBSSH2_SESSION* ssh = session->ssh;
  unsigned int userLen = (unsigned int)NQStrlen(params->user);

  const char* methods = libssh2_userauth_list(ssh, params->user, userLen);
  if (methods == NULL) {
    if (libssh2_userauth_authenticated(ssh))
      return "none";
    sshErrorMessage(ssh, "Listing authentication methods", error, errorSize);
    return NULL;
  }

  if (params->privateKey != NULL && params->privateKey[0] != '\0') {
    int ret = libssh2_userauth_publickey_frommemory(ssh, params->user, userLen, NULL, 0,
                                                    params->privateKey, NQStrlen(params->privateKey),
                                                    params->passphrase);
    if (ret == 0)
      return "publickey";
    sshErrorMessage(ssh, "Public key authentication", error, errorSize);
    return NULL;
  }

  const char* password = params->password != NULL ? params->password : "";

  if (NQStrstr(methods, "password") != NULL) {
    if (libssh2_userauth_password(ssh, params->user, password) == 0)
      return "password";
  }

  if (NQStrstr(methods, "keyboard-interactive") != NULL) {
    session->kbdintPassword = password;
    int ret = libssh2_userauth_keyboard_interactive_ex(ssh, params->user, userLen, &sshKbdintResponse);
    session->kbdintPassword = NULL;
    if (ret == 0)
      return "keyboard-interactive";
  }

  if (NQStrstr(methods, "password") == NULL && NQStrstr(methods, "keyboard-interactive") == NULL)
    NQSnprintf(error, errorSize, "Server does not accept passwords (offers: %s)", methods);
  else
    sshErrorMessage(ssh, "Authentication", error, errorSize);
  return NULL;
}

typedef struct ExecResult ExecResult;
struct ExecResult {
  NQByteBuffer out;
  NQByteBuffer err;
  int exitStatus;
};

static void execResultInit(ExecResult* result)
{
  NQByteBuffer_init(&result->out);
  NQByteBuffer_init(&result->err);
  result->exitStatus = -1;
}

static void execResultFinalize(ExecResult* result)
{
  NQByteBuffer_finalize(&result->out);
  NQByteBuffer_finalize(&result->err);
}

typedef enum ReadStatus {
  READ_OK,
  READ_FAILED,
  READ_TOO_LARGE,
} ReadStatus;

/* Reads one stream of `channel` to EOF; stream 0 is stdout, SSH_EXTENDED_DATA_STDERR stderr. */
static ReadStatus channelReadAll(LIBSSH2_CHANNEL* channel, int stream, NQByteBuffer* buffer, size_t limit)
{
  char chunk[32 * 1024];
  for (;;) {
    ssize_t n = libssh2_channel_read_ex(channel, stream, chunk, sizeof(chunk));
    if (n == 0)
      return READ_OK;
    if (n < 0)
      return READ_FAILED;
    if (NQByteBuffer_size(buffer) + (size_t)n > limit)
      return READ_TOO_LARGE;
    if (!NQByteBuffer_append(buffer, (const uint8_t*)chunk, (size_t)n))
      return READ_FAILED;
  }
}

/*
 * Runs `command` through the remote user's shell on a fresh channel, collecting
 * stdout and stderr (both NUL-terminated on success) and the exit status. The
 * caller holds session->lock. stdout is drained before stderr; the scripts
 * below only ever write a line or two to stderr, far below the channel window.
 */
static bool sshExec(SshSession* session, const char* command, ExecResult* result, char* error, size_t errorSize)
{
  LIBSSH2_SESSION* ssh = session->ssh;

  LIBSSH2_CHANNEL* channel = libssh2_channel_open_session(ssh);
  if (channel == NULL) {
    sshErrorMessage(ssh, "Opening a channel", error, errorSize);
    return false;
  }

  bool ok = false;
  ReadStatus status;
  if (libssh2_channel_exec(channel, command) != 0) {
    sshErrorMessage(ssh, "Running the remote command", error, errorSize);
  } else if ((status = channelReadAll(channel, 0, &result->out, SMAPSTRACK_OUTPUT_MAX)) != READ_OK) {
    if (status == READ_TOO_LARGE)
      NQSnprintf(error, errorSize, "Remote output exceeds %d MB", SMAPSTRACK_OUTPUT_MAX / (1024 * 1024));
    else
      sshErrorMessage(ssh, "Reading the remote output", error, errorSize);
  } else if (channelReadAll(channel, SSH_EXTENDED_DATA_STDERR, &result->err, 64 * 1024) != READ_OK) {
    sshErrorMessage(ssh, "Reading the remote error output", error, errorSize);
  } else {
    ok = true;
  }

  libssh2_channel_close(channel);
  if (ok) {
    libssh2_channel_wait_closed(channel);
    result->exitStatus = libssh2_channel_get_exit_status(channel);
  }
  libssh2_channel_free(channel);

  if (!ok)
    return false;

  const uint8_t nul = '\0';
  if (!NQByteBuffer_append(&result->out, &nul, 1) || !NQByteBuffer_append(&result->err, &nul, 1)) {
    NQSnprintf(error, errorSize, "Out of memory");
    return false;
  }
  return true;
}

/* The remote command's own complaint (first stderr line) when it exited non-zero. */
static void execFailureMessage(const ExecResult* result, char* error, size_t errorSize)
{
  const char* stderrText = (const char*)NQByteBuffer_data(&result->err);
  size_t len = 0;
  while (stderrText[len] != '\0' && stderrText[len] != '\n')
    len++;
  if (len > 0)
    NQSnprintf(error, errorSize, "%.*s", (int)len, stderrText);
  else
    NQSnprintf(error, errorSize, "Remote command failed (exit status %d)", result->exitStatus);
}

/* ------------------------------------------------------------ text parsing */

/* Splits the NUL-terminated text at *cursor into lines in place; NULL at the end. */
static char* nextLine(char** cursor)
{
  char* line = *cursor;
  if (*line == '\0')
    return NULL;
  char* eol = NQStrchr(line, '\n');
  if (eol != NULL) {
    *eol = '\0';
    *cursor = eol + 1;
  } else {
    *cursor = line + NQStrlen(line);
  }
  return line;
}

/* "Key:   value" → key, value (leading blanks skipped); false when there is no ':'. */
static bool splitField(char* line, char** key, char** value)
{
  char* colon = NQStrchr(line, ':');
  if (colon == NULL)
    return false;
  *colon = '\0';
  char* v = colon + 1;
  while (*v == ' ' || *v == '\t')
    v++;
  *key = line;
  *value = v;
  return true;
}

/* "1234 kB" or "1234" → 1234; anything else after the number is rejected. */
static bool parseCount(const char* value, uint64_t* result)
{
  char* end = NULL;
  uint64_t n = NQSimpleStrtoull(value, &end, 10);
  if (end == value)
    return false;
  while (*end == ' ' || *end == '\t')
    end++;
  if (*end != '\0' && NQStrcmp(end, "kB") != 0)
    return false;
  *result = n;
  return true;
}

static void trimRight(char* s)
{
  size_t len = NQStrlen(s);
  while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r'))
    s[--len] = '\0';
}

/* ------------------------------------------------------------ JSON plumbing */

/* Accumulate-and-decode plumbing for the endpoint's JSON body. */
typedef struct RequestContext RequestContext;
struct RequestContext {
  NQByteBuffer body;
  bool tooLarge;
};

static bool responseJsonWrite(void* userdata, const char* characters, size_t size)
{
  NQWebResponse* response = (NQWebResponse*)userdata;
  return NQWebResponse_write(response, characters, size) >= 0;
}

/* { "error": "..." } — the shape the client's api.ts unwraps for its messages. */
static int responseJsonError(NQJSONWriter* writer, int status, const char* message)
{
  NQJSONWriter_writeObjectBegin(writer);
  NQJSONWriter_writeKeyString(writer, "error", message);
  NQJSONWriter_writeObjectEnd(writer);
  NQJSONWriter_finalize(writer);
  return status;
}

static int responseFinish(NQJSONWriter* writer)
{
  NQJSONWriter_finalize(writer);
  return writer->hasError ? NQ_HTTP_INTERNAL_SERVER_ERROR : NQ_HTTP_OK;
}

static int requestBodyInit(NQWebRequest* request, void* data)
{
  NQ_UNUSED_PARAM(data);

  RequestContext* ctx = (RequestContext*)NQMalloc(sizeof(*ctx));
  if (ctx == NULL)
    return -NQ_ENOMEM;

  ctx->tooLarge = false;
  NQByteBuffer_init(&ctx->body);

  request->userdata = ctx;
  return 0;
}

static size_t requestBodyReceive(NQWebRequest* request, const char* data, size_t size)
{
  RequestContext* ctx = (RequestContext*)request->userdata;

  /* Drain oversized bodies rather than aborting, so the handler can answer in JSON. */
  if (ctx->tooLarge)
    return size;

  if (NQByteBuffer_size(&ctx->body) + size > SMAPSTRACK_REQUEST_BODY_MAX) {
    ctx->tooLarge = true;
    NQByteBuffer_clear(&ctx->body);
    return size;
  }

  (void)NQByteBuffer_append(&ctx->body, (const uint8_t*)data, size);
  return size;
}

static void requestBodyRelease(NQWebRequest* request)
{
  RequestContext* ctx = (RequestContext*)request->userdata;
  if (ctx == NULL)
    return;
  NQByteBuffer_finalize(&ctx->body);
  NQFree(ctx);
  request->userdata = NULL;
}

static NQJSON* requestBodyDecode(RequestContext* ctx, NQJSONWriter* writer, int* status)
{
  if (ctx->tooLarge) {
    *status = responseJsonError(writer, NQ_HTTP_REQUEST_ENTITY_TOO_LARGE, "Request body too large");
    return NULL;
  }

  size_t size = NQByteBuffer_size(&ctx->body);
  if (size == 0) {
    *status = responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "Request body must be valid JSON");
    return NULL;
  }

  NQJSON* root = NQJSON_parse2((const char*)NQByteBuffer_data(&ctx->body), size);
  if (root == NULL || !NQJSON_isObject(root)) {
    NQJSON_release(root);
    *status = responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "Request body must be a JSON object");
    return NULL;
  }

  return root;
}

static const char* optionalString(const NQJSON* json, const char* key)
{
  const char* value = NULL;
  if (!NQJSON_objectGetString(json, key, &value))
    return NULL;
  return value;
}

/* ------------------------------------------------------------------ connect */

static int connectRespond(const NQJSON* root, NQJSONWriter* writer)
{
  ConnectParams params = {
    .host = optionalString(root, "host"),
    .port = 22,
    .user = optionalString(root, "user"),
    .password = optionalString(root, "password"),
    .privateKey = optionalString(root, "private_key"),
    .passphrase = optionalString(root, "passphrase"),
  };

  if (params.host == NULL || params.host[0] == '\0')
    return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"host\" is required");
  if (params.user == NULL || params.user[0] == '\0')
    return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"user\" is required");

  int64_t port = 22;
  if (NQJSON_objectGet(root, "port") != NULL) {
    if (!NQJSON_objectGetInt64(root, "port", &port) || port < 1 || port > 65535)
      return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"port\" must be between 1 and 65535");
  }
  params.port = (uint16_t)port;

  char error[512];

  NQIPv4EndPoint ep;
  if (!resolveHost(params.host, params.port, &ep, error, sizeof(error)))
    return responseJsonError(writer, NQ_HTTP_BAD_GATEWAY, error);

  SshSession* session = (SshSession*)NQZeroMalloc(sizeof(*session));
  if (session == NULL)
    return responseJsonError(writer, NQ_HTTP_INTERNAL_SERVER_ERROR, "Out of memory");
  NQMutex_init(&session->lock);
  NQGenerateUUIDStringLower(session->id, sizeof(session->id));

  if (socketConnect(&ep, &session->socket, error, sizeof(error)) != 0) {
    NQMutex_finalize(&session->lock);
    NQFree(session);
    return responseJsonError(writer, NQ_HTTP_BAD_GATEWAY, error);
  }

  session->ssh = libssh2_session_init_ex(&sshAlloc, &sshFree, &sshRealloc, session);
  if (session->ssh == NULL) {
    sessionDestroy(session);
    return responseJsonError(writer, NQ_HTTP_INTERNAL_SERVER_ERROR, "Could not create an SSH session");
  }
  libssh2_session_set_blocking(session->ssh, 1);
  libssh2_session_set_timeout(session->ssh, SMAPSTRACK_SSH_TIMEOUT_MS);

  if (libssh2_session_handshake(session->ssh, (libssh2_socket_t)session->socket) != 0) {
    sshErrorMessage(session->ssh, "SSH handshake", error, sizeof(error));
    sessionDestroy(session);
    return responseJsonError(writer, NQ_HTTP_BAD_GATEWAY, error);
  }

  const char* authMethod = sshAuthenticate(session, &params, error, sizeof(error));
  if (authMethod == NULL) {
    sessionDestroy(session);
    return responseJsonError(writer, NQ_HTTP_UNAUTHORIZED, error);
  }

  /* One cheap round trip that also proves the remote side has a usable /proc. */
  ExecResult uname;
  execResultInit(&uname);
  bool probed = sshExec(session, "uname -snrm && test -r /proc/self/smaps", &uname, error, sizeof(error));
  if (probed && uname.exitStatus != 0) {
    NQSnprintf(error, sizeof(error), "Remote host has no readable /proc/<pid>/smaps (Linux required)");
    probed = false;
  }
  if (!probed) {
    execResultFinalize(&uname);
    sessionDestroy(session);
    return responseJsonError(writer, NQ_HTTP_BAD_GATEWAY, error);
  }
  char* unameText = (char*)NQByteBuffer_data(&uname.out);
  trimRight(unameText);
  char* unameEol = NQStrchr(unameText, '\n');
  if (unameEol != NULL)
    *unameEol = '\0';

  int keyType = LIBSSH2_HOSTKEY_TYPE_UNKNOWN;
  size_t keyLen = 0;
  (void)libssh2_session_hostkey(session->ssh, &keyLen, &keyType);
  char fingerprint[64];
  hostKeyFingerprint(session->ssh, fingerprint, sizeof(fingerprint));
  const char* banner = libssh2_session_banner_get(session->ssh);

  if (!sessionInsert(session)) {
    execResultFinalize(&uname);
    sessionDestroy(session);
    return responseJsonError(writer, NQ_HTTP_SERVICE_UNAVAILABLE, "Too many open SSH sessions, try again later");
  }

  NQJSONWriter_writeObjectBegin(writer);
  NQJSONWriter_writeKeyString(writer, "session", session->id);
  NQJSONWriter_writeKeyString(writer, "host", params.host);
  NQJSONWriter_writeKeyInt32(writer, "port", params.port);
  NQJSONWriter_writeKeyString(writer, "user", params.user);
  NQJSONWriter_writeKeyString(writer, "auth_method", authMethod);
  NQJSONWriter_writeKeyString(writer, "hostkey_type", hostKeyTypeName(keyType));
  NQJSONWriter_writeKeyString(writer, "fingerprint", fingerprint);
  if (banner != NULL)
    NQJSONWriter_writeKeyString(writer, "banner", banner);
  NQJSONWriter_writeKeyString(writer, "uname", unameText);
  NQJSONWriter_writeKeyString(writer, "libssh2_version", libssh2_version(0));
  NQJSONWriter_writeObjectEnd(writer);

  execResultFinalize(&uname);
  return responseFinish(writer);
}

/* -------------------------------------------------------------------- tree */

/* Bounds the command line naming every process, which has to fit one SSH packet. */
#define SMAPSTRACK_TREE_MAX 2048

/* Every process and its parent, one "<pid>/status:PPid:\t<ppid>" line each. */
static const char kParentsCommand[] = "cd /proc || exit 2; grep -s '^PPid:' [0-9]*/status; exit 0";

/*
 * Memory of the processes appended to kTreeCommandHead. One grep per kind of
 * file rather than one per process, which would be slow on small targets; its
 * -H prefix, "<pid>/<file>:", tells the processes apart. smaps_rollup is
 * missing before Linux 4.14, where the per-mapping smaps lines are summed.
 * "<pid>/fdinfo-ok:" marks processes whose descriptors can be read at all.
 * GPU drivers without fdinfo accounting are up to kGpuCommand, NVIDIA's to
 * nvidia-smi, which lists its processes. CPU time is read in one go, right
 * after the uptime it is measured against; a process name may hold newlines,
 * hence the pattern. Ticks are 100 a second wherever getconf is missing.
 */
/* Through xargs, as the descriptors of a whole host may not fit one command line. */
#define DRM_COMMAND \
  "printf '%s\\n' $f | xargs grep -sHE '^drm-(driver|pdev|client-id|memory-|resident-|total-)'; "

static const char kTreeCommandHead[] = "cd /proc || exit 2; pids='";
static const char kTreeCommandBody[] =
  "'; r=smaps; [ -e self/smaps_rollup ] && r=smaps_rollup; s=; m=; f=; c=; "
  "for p in $pids; do s=\"$s $p/status\"; m=\"$m $p/$r\"; f=\"$f $p/fdinfo/*\"; c=\"$c $p/stat\"; "
  "printf '%s/cmdline:' $p; tr '\\000\\n' '  ' 2>/dev/null < $p/cmdline; echo; "
  "set -- $p/fdinfo/*; [ -e \"$1\" ] && echo \"$p/fdinfo-ok:\"; done 2>/dev/null; "
  "echo \"hz:$(getconf CLK_TCK 2>/dev/null || echo 100)\"; u=; read -r u i 2>/dev/null < uptime; echo \"uptime:$u\"; "
  "grep -sHE '\\) [A-Za-z] -?[0-9]' $c; "
  "grep -sHE '^(Name|State|PPid|Threads|VmRSS|VmSwap):' $s; "
  "grep -sHE '^(Pss|Private_Clean|Private_Dirty):' $m; "
  DRM_COMMAND
  "grep -sm1 '^KernelPageSize:' self/smaps; ";
static const char kNvidiaCommand[] =
  "n=$(timeout 5 nvidia-smi -q -d PIDS 2>/dev/null) && echo '@@nvidia' && echo \"$n\"; "
  "exit 0";

/*
 * Memory accounting of GPU drivers from before the kernel had a common one
 * (drm-* in fdinfo), and of vendor drivers that never adopted it. Every driver
 * present is found by its files; each prints a layout of its own, which a rule
 * here turns into one line per process:
 *
 *   gpu:<source>:<pid, or "all" for the host>:<amount><unit>:<kind>[:<id>]
 *
 * with unit B (bytes), K (kB) or p (pages), and kind s (system RAM), v (video
 * memory) or b (graphics buffer, <id> telling those shared by processes
 * apart). Supporting another driver takes a rule and nothing else. The layouts
 * are those of the drivers' sources. debugfs is for root only, sysfs is not.
 *
 * Expects /proc as working directory and in $f the processes' fdinfo files.
 * The emulation server runs this very string, taken from this file.
 */
static const char kGpuCommand[] =
  "d=/sys/kernel/debug; x=; "
  /*
   * ARM Mali Midgard/Bifrost/Valhall. The contexts of a device are listed as
   * "kctx-<ptr> <pages> <pid>", in newer drivers as "kctx-<ptr> <comm> <pid>
   * <pages>", and in the oldest without a PID, leaving only the device's sum.
   */
  "g=$(cat $d/mali[0-9]*/gpu_memory 2>/dev/null | sed -n "
  "-e 's/^  kctx-[^ ]*  *\\([0-9][0-9]*\\)  *\\([0-9][0-9]*\\) *$/gpu:mali:\\2:\\1p:s/p' -e t "
  "-e 's/^  kctx-[^ ]* .* \\([0-9][0-9]*\\)  *\\([0-9][0-9]*\\) *$/gpu:mali:\\1:\\2p:s/p' -e t "
  "-e 's/^mali[^ ]*  *\\([0-9][0-9]*\\) *$/gpu:mali:all:\\1p:s/p'); "
  "[ -n \"$g\" ] && echo \"$g\"; "
  /* The same in sysfs, for bytes; total_gpu_mem includes imported buffers. */
  "case \"$g\" in *mali:[0-9]*) ;; *) "
  "for p in /sys/class/misc/mali[0-9]*/device/kprcs/[0-9]*; do "
  "if [ -r $p/private_gpu_mem ]; then read v < $p/private_gpu_mem; "
  "elif [ -r $p/total_gpu_mem ]; then read v < $p/total_gpu_mem; x=1; else continue; fi; "
  "echo \"gpu:mali:${p##*/}:${v}B:s\"; done;; esac 2>/dev/null; "
  /* Mali-400/450: "  <comm, 25 wide>  <pid>  <bytes>  ...". */
  "sed -n -e 's/^  .\\{25\\}  \\([0-9][0-9]*\\)  *\\([0-9][0-9]*\\) .*$/gpu:mali-utgard:\\1:\\2B:s/p' "
  "-e 's/^Mali mem usage: *\\([0-9][0-9]*\\).*$/gpu:mali-utgard:all:\\1B:s/p' "
  "$d/mali/gpu_memory 2>/dev/null; "
  /* Qualcomm KGSL: a directory per PID. What is mapped into the process is in its PSS already. */
  "for p in /sys/class/kgsl/kgsl/proc/[0-9]*; do "
  "if [ -r $p/gpumem_unmapped ]; then read v < $p/gpumem_unmapped; "
  "elif [ -r $p/kernel ]; then read v < $p/kernel; else continue; fi; "
  "echo \"gpu:kgsl:${p##*/}:${v}B:s\"; done 2>/dev/null; "
  /* NVIDIA Tegra: "<client> <comm> <pid> <size>K" for each heap. */
  "cat $d/nvmap/*/clients 2>/dev/null | sed -n "
  "-e 's/^total  *\\([0-9][0-9]*K\\) *$/gpu:nvmap:all:\\1:s/p' -e t "
  "-e 's/^.* \\([0-9][0-9]*\\)  *\\([0-9][0-9]*K\\) *$/gpu:nvmap:\\1:\\2:s/p'; "
  /* Vivante galcore: a "VidMem Usage (Process <pid>: <comm>):" table per process, its first row the sum. */
  "sed -n -e '/^VidMem Usage (Process/{s/^[^0-9]*\\([0-9][0-9]*\\).*$/\\1/;h;}' "
  "-e '/^All-Types/{s/^All-Types  *\\([0-9][0-9]*\\).*$/\\1/;G;"
  "s/^\\([0-9]*\\)\\n\\([0-9]*\\)$/gpu:galcore:\\2:\\1B:s/p;}' $d/gc/vidmem 2>/dev/null; "
  /* PowerVR: a directory per process, "<pid>" or "<pid>_<comm>"; UMA is system RAM, LMA the card's. */
  "for p in $d/pvr/pid/[0-9]*; do [ -r \"$p/process_stats\" ] || continue; "
  "n=${p##*/}; n=${n%%_*}; sed -n "
  "-e \"s/^MemoryUsageAlloc[A-Za-z]*UMA  *\\([0-9][0-9]*\\)$/gpu:pvr:$n:\\1B:s/p\" "
  "-e \"s/^MemoryUsageAlloc[A-Za-z]*LMA  *\\([0-9][0-9]*\\)$/gpu:pvr:$n:\\1B:v/p\" "
  "\"$p/process_stats\"; done 2>/dev/null; "
  "";

/*
 * Buffers for graphics and media, printed as kGpuCommand does and run after it.
 */
static const char kBufferCommand[] =
  /*
   * ION, the allocator before Linux 5.11, lists them per heap
   * as "%16s %16u %16zu": comm, PID and bytes, once for the process they are from.
   */
  "i=; for h in $d/ion/heaps/*; do case $h in *_shrink) continue;; esac; [ -r $h ] || continue; i=1; "
  "sed -n 's/^.\\{16\\}  *\\([0-9][0-9]*\\)  *\\([0-9][0-9]*\\)\\( *[0-9][0-9]*  *[0-9][0-9]*\\)\\{0,1\\} *$/gpu:ion:\\1:\\2B:b/p' $h; "
  "done 2>/dev/null; [ -n \"$i\" ] && echo 'gpu:ion:all:0B:b'; "
  /* Its successor, dma-buf heaps, by the descriptors held; fdinfo accounting includes those a GPU uses. */
  "[ -n \"$i$x\" ] || grep -sqE '^drm-(memory|resident|total)-' $f || "
  "for h in $(grep -slE '^exp_name:.*(system|cma|reserved|heap)' $f); do z=; n=; "
  "while read k v; do case $k in size:) z=$v;; ino:) n=$v;; esac; done < $h; "
  "[ -n \"$n\" ] && echo \"gpu:dmabuf:${h%%/*}:${z}B:b:$n\"; done 2>/dev/null; ";

typedef struct TreeProcess TreeProcess;
struct TreeProcess {
  uint64_t pid;
  uint64_t ppid;
  const char* name;
  const char* state;
  const char* cmdline;
  uint64_t threads;
  uint64_t rss;
  uint64_t swap;
  uint64_t pss;
  uint64_t private;
  uint64_t gpuVram;
  uint64_t gpuSystem;
  uint64_t buffers;
  /* In clock ticks; the start counts from boot. */
  uint64_t cpuTicks;
  uint64_t startTicks;
  bool hasCpu;
  bool hasRss;
  bool hasPss;
  bool fdinfoReadable;
};

/* One memory region of a DRM client; drivers report one or more of these counters for it. */
typedef struct DrmRegion DrmRegion;
struct DrmRegion {
  const char* name;
  uint64_t resident;
  uint64_t memory;
  uint64_t total;
  bool hasResident;
  bool hasMemory;
};

#define DRM_REGIONS_MAX 16

/* What one file descriptor's fdinfo says about the DRM client behind it. */
typedef struct DrmClient DrmClient;
struct DrmClient {
  TreeProcess* process;
  const char* fd;
  const char* driver;
  const char* device;
  const char* id;
  DrmRegion regions[DRM_REGIONS_MAX];
  size_t regionCount;
};

typedef struct DrmClientKey DrmClientKey;
struct DrmClientKey {
  const char* device;
  const char* id;
};

#define GPU_SOURCES_MAX 8

typedef struct TreeSummary TreeSummary;
struct TreeSummary {
  TreeProcess* processes;
  size_t count;
  DrmClientKey* seen;
  size_t seenCount;
  size_t seenCapacity;
  DrmClient client;
  uint64_t pageKb;
  /* Per-process sources found, for "gpu_sources". */
  const char* sources[GPU_SOURCES_MAX];
  size_t sourceCount;
  uint64_t hostKb;
  uint64_t ticksPerSecond;
  uint64_t uptimeMs;
  bool hasHost;
  bool buffers;
  bool drm;
  bool nvidia;
};

/*
 * Finds `root` and its descendants in kParentsCommand's output, parents before
 * children. Returns their number, 0 when `root` is not there, or -1 when out
 * of memory; the caller frees *result.
 */
static int treeCollect(char* text, uint64_t root, TreeProcess** result, bool* truncated)
{
  typedef struct Link { uint64_t pid; uint64_t ppid; } Link;
  Link* links = NULL;
  size_t linkCount = 0;
  size_t linkCapacity = 0;
  bool found = false;

  char* cursor = text;
  char* line;
  while ((line = nextLine(&cursor)) != NULL) {
    char* value = NQStrrchr(line, ':');
    if (value == NULL)
      continue;
    if (linkCount == linkCapacity) {
      size_t capacity = linkCapacity == 0 ? 256 : linkCapacity * 2;
      Link* grown = (Link*)NQRealloc(links, capacity * sizeof(*links));
      if (grown == NULL) {
        NQFree(links);
        return -1;
      }
      links = grown;
      linkCapacity = capacity;
    }
    links[linkCount].pid = NQSimpleStrtoull(line, NULL, 10);
    value++;
    while (*value == ' ' || *value == '\t')
      value++;
    links[linkCount].ppid = NQSimpleStrtoull(value, NULL, 10);
    found = found || links[linkCount].pid == root;
    linkCount++;
  }

  if (!found) {
    NQFree(links);
    return 0;
  }

  size_t capacity = linkCount < SMAPSTRACK_TREE_MAX ? linkCount : SMAPSTRACK_TREE_MAX;
  TreeProcess* processes = (TreeProcess*)NQZeroMalloc(capacity * sizeof(*processes));
  if (processes == NULL) {
    NQFree(links);
    return -1;
  }

  size_t count = 0;
  processes[count++].pid = root;
  for (size_t i = 0; i < count && !*truncated; ++i) {
    for (size_t j = 0; j < linkCount; ++j) {
      if (links[j].ppid != processes[i].pid || links[j].pid == root)
        continue;
      if (count == capacity) {
        *truncated = true;
        break;
      }
      processes[count++].pid = links[j].pid;
    }
  }

  NQFree(links);
  *result = processes;
  return (int)count;
}

/* The shell command reading the memory of `processes`; NULL when out of memory. */
static char* treeCommand(const TreeProcess* processes, size_t count)
{
  size_t size = sizeof(kTreeCommandHead) + sizeof(kTreeCommandBody) + sizeof(kGpuCommand) + sizeof(kBufferCommand) + sizeof(kNvidiaCommand) + count * 21;
  char* command = (char*)NQMalloc(size);
  if (command == NULL)
    return NULL;
  size_t len = (size_t)NQSnprintf(command, size, "%s", kTreeCommandHead);
  for (size_t i = 0; i < count; ++i)
    len += (size_t)NQSnprintf(command + len, size - len, "%llu ", (unsigned long long)processes[i].pid);
  NQSnprintf(command + len, size - len, "%s%s%s%s", kTreeCommandBody, kGpuCommand, kBufferCommand, kNvidiaCommand);
  return command;
}

static TreeProcess* treeProcess(TreeSummary* summary, uint64_t pid)
{
  for (size_t i = 0; i < summary->count; ++i) {
    if (summary->processes[i].pid == pid)
      return &summary->processes[i];
  }
  return NULL;
}

/* "1234 KiB", "5 MiB" or plain bytes → kB. */
static uint64_t parseSizeKb(const char* value)
{
  char* unit = NULL;
  uint64_t n = NQSimpleStrtoull(value, &unit, 10);
  while (*unit == ' ' || *unit == '\t')
    unit++;
  if (*unit == 'K')
    return n;
  if (*unit == 'M')
    return n * 1024;
  if (*unit == 'G')
    return n * 1024 * 1024;
  return n / 1024;
}

/* True the first time `id` on `device` comes by; memory is counted once however many hold it. */
static bool treeFirstSeen(TreeSummary* summary, const char* device, const char* id)
{
  for (size_t i = 0; i < summary->seenCount; ++i) {
    if (NQStrcmp(summary->seen[i].id, id) == 0 && NQStrcmp(summary->seen[i].device, device) == 0)
      return false;
  }
  if (summary->seenCount == summary->seenCapacity) {
    size_t capacity = summary->seenCapacity == 0 ? 64 : summary->seenCapacity * 2;
    DrmClientKey* grown = (DrmClientKey*)NQRealloc(summary->seen, capacity * sizeof(*grown));
    if (grown == NULL)
      return false;
    summary->seen = grown;
    summary->seenCapacity = capacity;
  }
  summary->seen[summary->seenCount].device = device;
  summary->seen[summary->seenCount].id = id;
  summary->seenCount++;
  return true;
}

/*
 * Adds the client collected so far to its process. Descriptors duplicated
 * within a process or inherited by a child refer to the same client and repeat
 * its figures, so each client counts once, for the first process holding it.
 */
static void drmClientFlush(TreeSummary* summary)
{
  DrmClient* client = &summary->client;
  if (client->process == NULL || client->regionCount == 0)
    return;
  summary->drm = true;

  const char* device = client->device != NULL ? client->device : client->driver != NULL ? client->driver : "";
  if (client->id != NULL && !treeFirstSeen(summary, device, client->id))
    return;

  for (size_t i = 0; i < client->regionCount; ++i) {
    const DrmRegion* region = &client->regions[i];
    uint64_t kb = region->hasResident ? region->resident : region->hasMemory ? region->memory : region->total;
    /* The card's own memory is "vram" (amdgpu, xe) or "local" (i915); the rest is system RAM. */
    if (NQCStrStartsWith(region->name, "vram") || NQCStrStartsWith(region->name, "local"))
      client->process->gpuVram += kb;
    else
      client->process->gpuSystem += kb;
  }
}

static DrmRegion* drmRegion(DrmClient* client, const char* name)
{
  for (size_t i = 0; i < client->regionCount; ++i) {
    if (NQStrcmp(client->regions[i].name, name) == 0)
      return &client->regions[i];
  }
  if (client->regionCount == DRM_REGIONS_MAX)
    return NULL;
  DrmRegion* region = &client->regions[client->regionCount++];
  region->name = name;
  return region;
}

static void drmLine(TreeSummary* summary, TreeProcess* process, const char* fd, const char* key, const char* value)
{
  DrmClient* client = &summary->client;
  if (client->process != process || client->fd == NULL || NQStrcmp(client->fd, fd) != 0) {
    drmClientFlush(summary);
    NQMemset(client, 0, sizeof(*client));
    client->process = process;
    client->fd = fd;
  }

  DrmRegion* region;
  if (NQStrcmp(key, "drm-driver") == 0) {
    client->driver = value;
  } else if (NQStrcmp(key, "drm-pdev") == 0) {
    client->device = value;
  } else if (NQStrcmp(key, "drm-client-id") == 0) {
    client->id = value;
  } else if (NQCStrStartsWith(key, "drm-resident-")) {
    if ((region = drmRegion(client, key + sizeof("drm-resident-") - 1)) != NULL) {
      region->resident = parseSizeKb(value);
      region->hasResident = true;
    }
  } else if (NQCStrStartsWith(key, "drm-memory-")) {
    if ((region = drmRegion(client, key + sizeof("drm-memory-") - 1)) != NULL) {
      region->memory = parseSizeKb(value);
      region->hasMemory = true;
    }
  } else if (NQCStrStartsWith(key, "drm-total-")) {
    if ((region = drmRegion(client, key + sizeof("drm-total-") - 1)) != NULL)
      region->total = parseSizeKb(value);
  }
}

/* Cuts `text` at its next ':' and returns what follows, NULL when there is none. */
static char* nextField(char* text)
{
  char* colon = text != NULL ? NQStrchr(text, ':') : NULL;
  if (colon == NULL)
    return NULL;
  *colon = '\0';
  return colon + 1;
}

/* What follows "gpu:" in a line of kGpuCommand's: <source>:<pid|all>:<amount><unit>:<kind>[:<id>]. */
static void gpuLine(TreeSummary* summary, char* source)
{
  char* owner = nextField(source);
  char* amount = nextField(owner);
  char* kind = nextField(amount);
  char* id = nextField(kind);
  if (kind == NULL)
    return;

  char* unit = NULL;
  uint64_t kb = NQSimpleStrtoull(amount, &unit, 10);
  if (unit == amount)
    return;
  if (*unit == 'p')
    kb *= summary->pageKb;
  else if (*unit == 'B')
    kb /= 1024;

  bool host = NQStrcmp(owner, "all") == 0;
  bool buffer = kind[0] == 'b';
  if (buffer) {
    summary->buffers = true;
  } else if (host) {
    summary->hostKb += kb;
    summary->hasHost = true;
  } else {
    size_t i = 0;
    while (i < summary->sourceCount && NQStrcmp(summary->sources[i], source) != 0)
      i++;
    if (i == summary->sourceCount && i < GPU_SOURCES_MAX)
      summary->sources[summary->sourceCount++] = source;
  }
  if (host)
    return;

  uint64_t pid = NQSimpleStrtoull(owner, NULL, 10);
  /* Kernel drivers' own buffers are listed under PID 1, which did not allocate them. */
  TreeProcess* process = buffer && pid <= 1 ? NULL : treeProcess(summary, pid);
  if (process == NULL || (id != NULL && !treeFirstSeen(summary, source, id)))
    return;
  if (buffer)
    process->buffers += kb;
  else if (kind[0] == 'v')
    process->gpuVram += kb;
  else
    process->gpuSystem += kb;
}

static void treeProcessLine(TreeProcess* process, const char* key, const char* value)
{
  uint64_t count;
  if (NQStrcmp(key, "Name") == 0) {
    process->name = value;
  } else if (NQStrcmp(key, "State") == 0) {
    process->state = value;
  } else if (NQStrcmp(key, "PPid") == 0) {
    process->ppid = NQSimpleStrtoull(value, NULL, 10);
  } else if (NQStrcmp(key, "Threads") == 0) {
    process->threads = NQSimpleStrtoull(value, NULL, 10);
  } else if (!parseCount(value, &count)) {
    return;
  } else if (NQStrcmp(key, "VmRSS") == 0) {
    process->rss = count;
    process->hasRss = true;
  } else if (NQStrcmp(key, "VmSwap") == 0) {
    process->swap = count;
  } else if (NQStrcmp(key, "Pss") == 0) {
    process->pss += count;
    process->hasPss = true;
  } else if (NQStrcmp(key, "Private_Clean") == 0 || NQStrcmp(key, "Private_Dirty") == 0) {
    process->private += count;
  }
}

/* The numbers of a /proc line, separated by spaces, into `fields`; returns how many there were. */
static size_t parseNumbers(const char* text, uint64_t* fields, size_t capacity)
{
  size_t count = 0;
  while (count < capacity) {
    while (*text == ' ')
      text++;
    /* A few fields are signed; none of those is used. */
    if (*text == '-')
      text++;
    char* end = NULL;
    fields[count] = NQSimpleStrtoull(text, &end, 10);
    if (end == text)
      break;
    count++;
    text = end;
  }
  return count;
}

/* /proc/<pid>/stat: "pid (name) state ppid …", where the name may hold anything. */
static void treeStatLine(TreeProcess* process, const char* line)
{
  const char* p = NQStrrchr(line, ')');
  if (p == NULL || p[1] != ' ' || p[2] == '\0')
    return;
  /* From field 4, ppid: utime is field 14, stime 15 and starttime 22. */
  uint64_t fields[19];
  if (parseNumbers(p + 3, fields, 19) < 19)
    return;
  process->cpuTicks = fields[10] + fields[11];
  process->startTicks = fields[18];
  process->hasCpu = true;
}

/* "9802.55" seconds in ms; 0 when unreadable. */
static uint64_t parseUptimeMs(const char* value)
{
  char* end = NULL;
  uint64_t ms = NQSimpleStrtoull(value, &end, 10) * 1000;
  if (end != value && *end == '.') {
    uint64_t scale = 100;
    for (const char* p = end + 1; *p >= '0' && *p <= '9' && scale > 0; ++p, scale /= 10)
      ms += (uint64_t)(*p - '0') * scale;
  }
  return ms;
}

/*
 * Reads what the commands above print into the summary's processes.
 */
static void treeParse(TreeSummary* summary, char* text)
{
  TreeProcess* current = NULL;
  summary->pageKb = 4;
  summary->ticksPerSecond = 100;

  char* cursor = text;
  char* line;
  char* key;
  char* value;
  while ((line = nextLine(&cursor)) != NULL) {
    if (NQStrcmp(line, "@@nvidia") == 0) {
      summary->nvidia = true;
      current = NULL;
      continue;
    }
    if (summary->nvidia) {
      /* "    Process ID    : 1234", later "    Used GPU Memory    : 45 MiB". */
      while (*line == ' ' || *line == '\t')
        line++;
      if (!splitField(line, &key, &value))
        continue;
      trimRight(key);
      if (NQStrcmp(key, "Process ID") == 0)
        current = treeProcess(summary, NQSimpleStrtoull(value, NULL, 10));
      else if (NQStrcmp(key, "Used GPU Memory") == 0 && current != NULL)
        current->gpuVram += parseSizeKb(value);
      continue;
    }

    if (NQCStrStartsWith(line, "gpu:")) {
      gpuLine(summary, line + 4);
      continue;
    }

    /* "<file>:<rest>", where <file> is <pid>/<name> for most. */
    char* rest;
    if (!splitField(line, &line, &rest))
      continue;
    if (NQStrcmp(line, "KernelPageSize") == 0) {
      uint64_t kb;
      if (parseCount(rest, &kb) && kb > 0)
        summary->pageKb = kb;
      continue;
    }
    if (NQStrcmp(line, "hz") == 0) {
      uint64_t hz;
      if (parseCount(rest, &hz) && hz > 0)
        summary->ticksPerSecond = hz;
      continue;
    }
    if (NQStrcmp(line, "uptime") == 0) {
      summary->uptimeMs = parseUptimeMs(rest);
      continue;
    }
    char* file = NULL;
    uint64_t pid = NQSimpleStrtoull(line, &file, 10);
    if (file == line || *file != '/')
      continue;
    file++;
    if (current == NULL || current->pid != pid)
      current = treeProcess(summary, pid);
    if (current == NULL)
      continue;

    if (NQStrcmp(file, "cmdline") == 0) {
      trimRight(rest);
      current->cmdline = rest;
    } else if (NQStrcmp(file, "fdinfo-ok") == 0) {
      current->fdinfoReadable = true;
    } else if (NQStrcmp(file, "stat") == 0) {
      treeStatLine(current, rest);
    } else if (splitField(rest, &key, &value)) {
      if (NQCStrStartsWith(file, "fdinfo/"))
        drmLine(summary, current, file, key, value);
      else
        treeProcessLine(current, key, value);
    }
  }
  drmClientFlush(summary);
}

/* Where per-process GPU figures came from, as an array named `key`. */
static void gpuSourcesWrite(NQJSONWriter* writer, const char* key, const TreeSummary* summary)
{
  NQJSONWriter_writeKeyArrayBegin(writer, key);
  if (summary->drm)
    NQJSONWriter_writeString(writer, "drm");
  for (size_t i = 0; i < summary->sourceCount; ++i)
    NQJSONWriter_writeString(writer, summary->sources[i]);
  if (summary->nvidia)
    NQJSONWriter_writeString(writer, "nvidia-smi");
  NQJSONWriter_writeArrayEnd(writer);
}

static int treeWrite(char* text, uint64_t root, TreeProcess* processes, size_t count, bool truncated, NQTimeMs started, NQJSONWriter* writer)
{
  TreeSummary summary;
  NQMemset(&summary, 0, sizeof(summary));
  summary.processes = processes;
  summary.count = count;

  NQJSONWriter_writeObjectBegin(writer);
  NQJSONWriter_writeKeyUint64(writer, "pid", root);
  NQJSONWriter_writeKeyInt64(writer, "time", started);
  treeParse(&summary, text);

  NQJSONWriter_writeKeyInt64(writer, "elapsed_ms", NQGetTimeMs() - started);
  if (summary.uptimeMs > 0)
    NQJSONWriter_writeKeyUint64(writer, "uptime_ms", summary.uptimeMs);
  NQJSONWriter_writeKeyBool(writer, "truncated", truncated);
  gpuSourcesWrite(writer, "gpu_sources", &summary);
  if (summary.hasHost)
    NQJSONWriter_writeKeyUint64(writer, "gpu_host_kb", summary.hostKb);

  NQJSONWriter_writeKeyArrayBegin(writer, "processes");
  for (size_t i = 0; i < count; ++i) {
    const TreeProcess* process = &processes[i];
    /* Gone before its status could be read. */
    if (process->name == NULL)
      continue;
    NQJSONWriter_writeObjectBegin(writer);
    NQJSONWriter_writeKeyUint64(writer, "pid", process->pid);
    NQJSONWriter_writeKeyUint64(writer, "ppid", process->ppid);
    NQJSONWriter_writeKeyString(writer, "name", process->name);
    if (process->state != NULL)
      NQJSONWriter_writeKeyString(writer, "state", process->state);
    NQJSONWriter_writeKeyUint64(writer, "threads", process->threads);
    if (process->hasCpu) {
      NQJSONWriter_writeKeyUint64(writer, "cpu_ms", process->cpuTicks * 1000 / summary.ticksPerSecond);
      NQJSONWriter_writeKeyUint64(writer, "start_ms", process->startTicks * 1000 / summary.ticksPerSecond);
    }
    if (process->hasRss) {
      NQJSONWriter_writeKeyUint64(writer, "rss_kb", process->rss);
      NQJSONWriter_writeKeyUint64(writer, "swap_kb", process->swap);
    }
    if (process->hasPss) {
      NQJSONWriter_writeKeyUint64(writer, "pss_kb", process->pss);
      NQJSONWriter_writeKeyUint64(writer, "private_kb", process->private);
    }
    if (summary.nvidia || summary.sourceCount > 0 || process->fdinfoReadable) {
      NQJSONWriter_writeKeyUint64(writer, "gpu_vram_kb", process->gpuVram);
      NQJSONWriter_writeKeyUint64(writer, "gpu_system_kb", process->gpuSystem);
    }
    if (summary.buffers)
      NQJSONWriter_writeKeyUint64(writer, "buffers_kb", process->buffers);
    NQJSONWriter_writeKeyString(writer, "cmdline", process->cmdline != NULL ? process->cmdline : "");
    NQJSONWriter_writeObjectEnd(writer);
  }
  NQJSONWriter_writeArrayEnd(writer);
  NQJSONWriter_writeObjectEnd(writer);

  NQFree(summary.seen);
  return responseFinish(writer);
}

/* tree: memory of a process and all its descendants; one command finds them, a second reads them. */
static int treeRespond(const NQJSON* root, NQJSONWriter* writer)
{
  const char* id = optionalString(root, "session");
  if (id == NULL || id[0] == '\0')
    return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"session\" is required");
  int64_t pid = 0;
  if (!NQJSON_objectGetInt64(root, "pid", &pid) || pid < 1 || pid > NQ_INT32_MAX)
    return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"pid\" must be a positive integer");

  SshSession* session = sessionAcquire(id);
  if (session == NULL)
    return responseJsonError(writer, NQ_HTTP_NOT_FOUND, "SSH session expired or not found, connect again");

  NQTimeMs started = NQGetTimeMs();
  char error[512];
  ExecResult parents;
  ExecResult memory;
  execResultInit(&parents);
  execResultInit(&memory);
  TreeProcess* processes = NULL;
  char* command = NULL;
  bool truncated = false;
  int count = 0;

  NQMutex_lock(&session->lock);
  bool ok = sshExec(session, kParentsCommand, &parents, error, sizeof(error));
  if (ok && parents.exitStatus == 0) {
    count = treeCollect((char*)NQByteBuffer_data(&parents.out), (uint64_t)pid, &processes, &truncated);
    if (count > 0 && (command = treeCommand(processes, (size_t)count)) != NULL)
      ok = sshExec(session, command, &memory, error, sizeof(error));
  }
  NQMutex_unlock(&session->lock);

  int status;
  if (!ok) {
    /* A transport failure leaves the session unusable; let the client reconnect. */
    sessionClose(session);
    status = responseJsonError(writer, NQ_HTTP_BAD_GATEWAY, error);
  } else if (parents.exitStatus != 0) {
    execFailureMessage(&parents, error, sizeof(error));
    status = responseJsonError(writer, NQ_HTTP_PRECONDITION_FAILED, error);
  } else if (count == 0) {
    NQSnprintf(error, sizeof(error), "Process %lld is not running", (long long)pid);
    status = responseJsonError(writer, NQ_HTTP_PRECONDITION_FAILED, error);
  } else if (command == NULL) {
    status = responseJsonError(writer, NQ_HTTP_INTERNAL_SERVER_ERROR, "Out of memory");
  } else if (memory.exitStatus != 0) {
    execFailureMessage(&memory, error, sizeof(error));
    status = responseJsonError(writer, NQ_HTTP_PRECONDITION_FAILED, error);
  } else {
    status = treeWrite((char*)NQByteBuffer_data(&memory.out), (uint64_t)pid, processes, (size_t)count, truncated, started, writer);
  }

  NQFree(command);
  NQFree(processes);
  execResultFinalize(&memory);
  execResultFinalize(&parents);
  sessionRelease(session);
  return status;
}

/* --------------------------------------------------------------- processes */

/*
 * POSIX sh, so busybox targets work too. Prints the user table, then one
 * record per process: "@<pid>", its status file, and "#<cmdline>" with the
 * NUL separators turned into spaces. Processes that exit mid-walk just leave
 * an empty record behind, which the parser skips. After "@@gpu" and all PIDs
 * comes their GPU memory; see kGpuCommand.
 */
static const char kProcessesCommand[] =
  "echo '@@passwd'; (getent passwd || cat /etc/passwd) 2>/dev/null; "
  "cd /proc || exit 2; "
  "for p in [0-9]*; do "
  "echo \"@$p\"; cat \"$p/status\" 2>/dev/null; "
  "printf '#'; tr '\\000' ' ' < \"$p/cmdline\" 2>/dev/null; echo; "
  "done; "
  "echo '@@gpu' [0-9]*; f='[0-9]*/fdinfo/*'; "
  "grep -sm1 '^KernelPageSize:' self/smaps; "
  DRM_COMMAND;

typedef struct UserEntry UserEntry;
struct UserEntry {
  uint64_t uid;
  const char* name;
};

typedef struct ProcessInfo ProcessInfo;
struct ProcessInfo {
  uint64_t pid;
  const char* name;
  const char* state;
  const char* cmdline;
  uint64_t ppid;
  uint64_t uid;
  uint64_t threads;
  uint64_t rss;
  uint64_t swap;
  bool hasUid;
  bool hasRss;
};

static const char* userName(const UserEntry* users, size_t count, uint64_t uid)
{
  for (size_t i = 0; i < count; ++i) {
    if (users[i].uid == uid)
      return users[i].name;
  }
  return NULL;
}

static void processWrite(NQJSONWriter* writer, const ProcessInfo* proc, const UserEntry* users, size_t userCount)
{
  /* Gone before its status could be read. */
  if (proc->name == NULL)
    return;

  NQJSONWriter_writeObjectBegin(writer);
  NQJSONWriter_writeKeyUint64(writer, "pid", proc->pid);
  NQJSONWriter_writeKeyUint64(writer, "ppid", proc->ppid);
  NQJSONWriter_writeKeyString(writer, "name", proc->name);
  if (proc->state != NULL)
    NQJSONWriter_writeKeyString(writer, "state", proc->state);
  if (proc->hasUid) {
    NQJSONWriter_writeKeyUint64(writer, "uid", proc->uid);
    const char* user = userName(users, userCount, proc->uid);
    if (user != NULL)
      NQJSONWriter_writeKeyString(writer, "user", user);
  }
  NQJSONWriter_writeKeyUint64(writer, "threads", proc->threads);
  if (proc->hasRss) {
    NQJSONWriter_writeKeyUint64(writer, "rss_kb", proc->rss);
    NQJSONWriter_writeKeyUint64(writer, "swap_kb", proc->swap);
  }
  NQJSONWriter_writeKeyString(writer, "cmdline", proc->cmdline != NULL ? proc->cmdline : "");
  /* Kernel threads have no user address space, hence nothing to track. */
  NQJSONWriter_writeKeyBool(writer, "kernel_thread", !proc->hasRss && (proc->cmdline == NULL || proc->cmdline[0] == '\0'));
  NQJSONWriter_writeObjectEnd(writer);
}

/* The whole command behind "processes"; NULL when out of memory. */
static char* processesCommand(void)
{
  size_t size = sizeof(kProcessesCommand) + sizeof(kGpuCommand) + sizeof(kNvidiaCommand);
  char* command = (char*)NQMalloc(size);
  if (command != NULL)
    NQSnprintf(command, size, "%s%s%s", kProcessesCommand, kGpuCommand, kNvidiaCommand);
  return command;
}

/* "gpu": its sources and the processes using it. `pids` is the list after "@@gpu", `text` what follows it. */
static void processesGpuWrite(char* pids, char* text, NQJSONWriter* writer)
{
  size_t capacity = 1;
  for (const char* p = pids; *p != '\0'; ++p)
    capacity += *p == ' ';

  TreeSummary summary;
  NQMemset(&summary, 0, sizeof(summary));
  summary.processes = (TreeProcess*)NQZeroMalloc(capacity * sizeof(*summary.processes));
  if (summary.processes == NULL)
    return;
  while (summary.count < capacity) {
    char* end = NULL;
    while (*pids == ' ')
      pids++;
    uint64_t pid = NQSimpleStrtoull(pids, &end, 10);
    if (end == pids)
      break;
    summary.processes[summary.count++].pid = pid;
    pids = end;
  }

  NQJSONWriter_writeKeyObjectBegin(writer, "gpu");
  treeParse(&summary, text);
  gpuSourcesWrite(writer, "sources", &summary);
  if (summary.hasHost)
    NQJSONWriter_writeKeyUint64(writer, "host_kb", summary.hostKb);
  NQJSONWriter_writeKeyArrayBegin(writer, "processes");
  for (size_t i = 0; i < summary.count; ++i) {
    const TreeProcess* process = &summary.processes[i];
    if (process->gpuVram == 0 && process->gpuSystem == 0)
      continue;
    NQJSONWriter_writeObjectBegin(writer);
    NQJSONWriter_writeKeyUint64(writer, "pid", process->pid);
    NQJSONWriter_writeKeyUint64(writer, "vram_kb", process->gpuVram);
    NQJSONWriter_writeKeyUint64(writer, "system_kb", process->gpuSystem);
    NQJSONWriter_writeObjectEnd(writer);
  }
  NQJSONWriter_writeArrayEnd(writer);
  NQJSONWriter_writeObjectEnd(writer);

  NQFree(summary.seen);
  NQFree(summary.processes);
}

static int processesWrite(char* text, NQJSONWriter* writer)
{
  UserEntry* users = NULL;
  size_t userCount = 0;
  size_t userCapacity = 0;

  char* cursor = text;
  char* line = nextLine(&cursor);

  /* "name:x:uid:gid:..." lines up to the first process record. */
  if (line != NULL && NQStrcmp(line, "@@passwd") == 0) {
    while ((line = nextLine(&cursor)) != NULL && line[0] != '@') {
      char* nameEnd = NQStrchr(line, ':');
      char* uidField = nameEnd != NULL ? NQStrchr(nameEnd + 1, ':') : NULL;
      if (uidField == NULL)
        continue;
      *nameEnd = '\0';
      char* end = NULL;
      uint64_t uid = NQSimpleStrtoull(uidField + 1, &end, 10);
      if (end == uidField + 1)
        continue;
      if (userCount == userCapacity) {
        size_t capacity = userCapacity == 0 ? 64 : userCapacity * 2;
        UserEntry* grown = (UserEntry*)NQRealloc(users, capacity * sizeof(*users));
        if (grown == NULL)
          break;
        users = grown;
        userCapacity = capacity;
      }
      users[userCount].uid = uid;
      users[userCount].name = line;
      userCount++;
    }
  }

  NQJSONWriter_writeObjectBegin(writer);
  NQJSONWriter_writeKeyInt64(writer, "time", NQGetTimeMs());
  NQJSONWriter_writeKeyArrayBegin(writer, "processes");

  ProcessInfo proc;
  NQMemset(&proc, 0, sizeof(proc));
  bool open = false;
  char* gpuPids = NULL;

  for (; line != NULL; line = nextLine(&cursor)) {
    if (NQCStrStartsWith(line, "@@gpu")) {
      gpuPids = line + sizeof("@@gpu") - 1;
      break;
    }
    if (line[0] == '@') {
      if (open)
        processWrite(writer, &proc, users, userCount);
      NQMemset(&proc, 0, sizeof(proc));
      proc.pid = NQSimpleStrtoull(line + 1, NULL, 10);
      open = true;
      continue;
    }
    if (!open)
      continue;
    if (line[0] == '#') {
      proc.cmdline = line + 1;
      trimRight(line + 1);
      continue;
    }

    char* key;
    char* value;
    if (!splitField(line, &key, &value))
      continue;

    if (NQStrcmp(key, "Name") == 0) {
      proc.name = value;
    } else if (NQStrcmp(key, "State") == 0) {
      proc.state = value;
    } else if (NQStrcmp(key, "PPid") == 0) {
      proc.ppid = NQSimpleStrtoull(value, NULL, 10);
    } else if (NQStrcmp(key, "Uid") == 0) {
      /* Real uid first; effective, saved and fs uids follow. */
      proc.uid = NQSimpleStrtoull(value, NULL, 10);
      proc.hasUid = true;
    } else if (NQStrcmp(key, "Threads") == 0) {
      proc.threads = NQSimpleStrtoull(value, NULL, 10);
    } else if (NQStrcmp(key, "VmRSS") == 0) {
      proc.hasRss = parseCount(value, &proc.rss);
    } else if (NQStrcmp(key, "VmSwap") == 0) {
      (void)parseCount(value, &proc.swap);
    }
  }
  if (open)
    processWrite(writer, &proc, users, userCount);

  NQJSONWriter_writeArrayEnd(writer);
  if (gpuPids != NULL)
    processesGpuWrite(gpuPids, cursor, writer);
  NQJSONWriter_writeObjectEnd(writer);

  NQFree(users);
  return responseFinish(writer);
}

/* ------------------------------------------------------------------ sample */

/* Every per-mapping counter smaps can carry, in kB; older kernels print a subset. */
static const struct {
  const char* smaps;
  const char* json;
} kSmapsFields[] = {
  { "Size", "size" },
  { "Rss", "rss" },
  { "Pss", "pss" },
  { "Pss_Dirty", "pss_dirty" },
  { "Pss_Anon", "pss_anon" },
  { "Pss_File", "pss_file" },
  { "Pss_Shmem", "pss_shmem" },
  { "Shared_Clean", "shared_clean" },
  { "Shared_Dirty", "shared_dirty" },
  { "Private_Clean", "private_clean" },
  { "Private_Dirty", "private_dirty" },
  { "Referenced", "referenced" },
  { "Anonymous", "anonymous" },
  { "KSM", "ksm" },
  { "LazyFree", "lazy_free" },
  { "AnonHugePages", "anon_huge_pages" },
  { "ShmemPmdMapped", "shmem_pmd_mapped" },
  { "FilePmdMapped", "file_pmd_mapped" },
  { "Shared_Hugetlb", "shared_hugetlb" },
  { "Private_Hugetlb", "private_hugetlb" },
  { "Swap", "swap" },
  { "SwapPss", "swap_pss" },
  { "Locked", "locked" },
};

#define SMAPS_FIELD_COUNT (sizeof(kSmapsFields) / sizeof(kSmapsFields[0]))

/* All mappings of one backing object (a file, [heap], anonymous memory, ...) summed. */
typedef struct MemComponent MemComponent;
struct MemComponent {
  const char* name;
  const char* kind;
  uint32_t count;
  uint64_t values[SMAPS_FIELD_COUNT];
};

typedef struct SmapsSummary SmapsSummary;
struct SmapsSummary {
  MemComponent* items;
  size_t count;
  size_t capacity;
  MemComponent totals;
  uint32_t present;
};

static int smapsFieldIndex(const char* key)
{
  for (size_t i = 0; i < SMAPS_FIELD_COUNT; ++i) {
    if (NQStrcmp(kSmapsFields[i].smaps, key) == 0)
      return (int)i;
  }
  return -1;
}

static bool hasSharedObjectName(const char* path)
{
  const char* base = NQStrrchr(path, '/');
  const char* so = NQStrstr(base != NULL ? base : path, ".so");
  return so != NULL && (so[3] == '\0' || so[3] == '.' || so[3] == ' ');
}

/* Coarse category, so the client can group and colour components. */
static const char* mappingKind(const char* name)
{
  if (name[0] == '\0' || NQCStrStartsWith(name, "[anon:"))
    return "anon";
  if (NQStrcmp(name, "[heap]") == 0)
    return "heap";
  if (NQCStrStartsWith(name, "[stack"))
    return "stack";
  if (NQCStrStartsWith(name, "[anon_shmem") || NQCStrStartsWith(name, "/memfd:")
      || NQCStrStartsWith(name, "/dev/shm/") || NQCStrStartsWith(name, "/SYSV"))
    return "shmem";
  if (name[0] == '[')
    return "kernel";
  if (name[0] == '/')
    return hasSharedObjectName(name) ? "library" : "file";
  return "other";
}

/* "start-end perms offset dev inode [path]" — told apart from "Key: value" lines by its first token. */
static bool isMappingHeader(const char* line)
{
  const char* p = line;
  bool dash = false;
  while (*p != '\0' && *p != ' ') {
    if (*p == '-')
      dash = true;
    p++;
  }
  return dash && p > line && p[-1] != ':';
}

static char* mappingName(char* header)
{
  char* p = header;
  for (int field = 0; field < 5; ++field) {
    while (*p != '\0' && *p != ' ')
      p++;
    while (*p == ' ')
      p++;
  }
  trimRight(p);
  return p;
}

static MemComponent* smapsComponent(SmapsSummary* summary, const char* name)
{
  /* Consecutive mappings usually belong to the same object, so check the last one first. */
  if (summary->count > 0 && NQStrcmp(summary->items[summary->count - 1].name, name) == 0)
    return &summary->items[summary->count - 1];
  for (size_t i = 0; i < summary->count; ++i) {
    if (NQStrcmp(summary->items[i].name, name) == 0)
      return &summary->items[i];
  }

  if (summary->count == summary->capacity) {
    size_t capacity = summary->capacity == 0 ? 128 : summary->capacity * 2;
    MemComponent* grown = (MemComponent*)NQRealloc(summary->items, capacity * sizeof(*grown));
    if (grown == NULL)
      return NULL;
    summary->items = grown;
    summary->capacity = capacity;
  }

  MemComponent* component = &summary->items[summary->count++];
  NQMemset(component, 0, sizeof(*component));
  component->name = name;
  component->kind = mappingKind(name);
  return component;
}

static void memComponentWriteValues(NQJSONWriter* writer, const MemComponent* component, uint32_t present)
{
  NQJSONWriter_writeKeyUint32(writer, "count", component->count);
  for (size_t i = 0; i < SMAPS_FIELD_COUNT; ++i) {
    if (present & (1u << i))
      NQJSONWriter_writeKeyUint64(writer, kSmapsFields[i].json, component->values[i]);
  }
}

/* status lines worth plotting: the Vm*, Rss* and Hugetlb* sizes plus a couple of counts. */
static bool isStatusMemoryKey(const char* key)
{
  return NQCStrStartsWith(key, "Vm") || NQCStrStartsWith(key, "Rss") || NQCStrStartsWith(key, "Hugetlb")
         || NQStrcmp(key, "Threads") == 0 || NQStrcmp(key, "FDSize") == 0;
}

static int sampleWrite(char* text, uint64_t pid, NQTimeMs started, NQJSONWriter* writer)
{
  enum { SECTION_NONE, SECTION_STATUS, SECTION_SMAPS, SECTION_MEMINFO } section = SECTION_NONE;

  SmapsSummary summary;
  NQMemset(&summary, 0, sizeof(summary));
  MemComponent* current = NULL;

  const char* name = NULL;
  const char* state = NULL;

  NQJSONWriter_writeObjectBegin(writer);
  NQJSONWriter_writeKeyUint64(writer, "pid", pid);
  NQJSONWriter_writeKeyInt64(writer, "time", started);

  /* status and meminfo are written as they are read; smaps is summed and written after. */
  char* cursor = text;
  char* line;
  while ((line = nextLine(&cursor)) != NULL) {
    if (line[0] == '@' && line[1] == '@') {
      if (section == SECTION_STATUS || section == SECTION_MEMINFO)
        NQJSONWriter_writeObjectEnd(writer);
      if (NQStrcmp(line, "@@status") == 0) {
        section = SECTION_STATUS;
        NQJSONWriter_writeKeyObjectBegin(writer, "status");
      } else if (NQStrcmp(line, "@@smaps") == 0) {
        section = SECTION_SMAPS;
      } else if (NQStrcmp(line, "@@meminfo") == 0) {
        section = SECTION_MEMINFO;
        NQJSONWriter_writeKeyObjectBegin(writer, "meminfo");
      } else {
        section = SECTION_NONE;
      }
      continue;
    }

    if (section == SECTION_SMAPS && isMappingHeader(line)) {
      current = smapsComponent(&summary, mappingName(line));
      if (current != NULL)
        current->count++;
      summary.totals.count++;
      continue;
    }

    char* key;
    char* value;
    if (!splitField(line, &key, &value))
      continue;
    uint64_t count;

    switch (section) {
    case SECTION_STATUS:
      if (NQStrcmp(key, "Name") == 0)
        name = value;
      else if (NQStrcmp(key, "State") == 0)
        state = value;
      else if (isStatusMemoryKey(key) && parseCount(value, &count))
        NQJSONWriter_writeKeyUint64(writer, key, count);
      break;
    case SECTION_MEMINFO:
      if (parseCount(value, &count))
        NQJSONWriter_writeKeyUint64(writer, key, count);
      break;
    case SECTION_SMAPS: {
      int index = smapsFieldIndex(key);
      if (index < 0 || !parseCount(value, &count))
        break;
      summary.present |= 1u << index;
      summary.totals.values[index] += count;
      if (current != NULL)
        current->values[index] += count;
      break;
    }
    default:
      break;
    }
  }
  if (section == SECTION_STATUS || section == SECTION_MEMINFO)
    NQJSONWriter_writeObjectEnd(writer);

  if (name != NULL)
    NQJSONWriter_writeKeyString(writer, "name", name);
  if (state != NULL)
    NQJSONWriter_writeKeyString(writer, "state", state);
  NQJSONWriter_writeKeyInt64(writer, "elapsed_ms", NQGetTimeMs() - started);

  NQJSONWriter_writeKeyArrayBegin(writer, "fields");
  for (size_t i = 0; i < SMAPS_FIELD_COUNT; ++i) {
    if (summary.present & (1u << i))
      NQJSONWriter_writeString(writer, kSmapsFields[i].json);
  }
  NQJSONWriter_writeArrayEnd(writer);

  NQJSONWriter_writeKeyObjectBegin(writer, "totals");
  memComponentWriteValues(writer, &summary.totals, summary.present);
  NQJSONWriter_writeObjectEnd(writer);

  NQJSONWriter_writeKeyArrayBegin(writer, "components");
  for (size_t i = 0; i < summary.count; ++i) {
    const MemComponent* component = &summary.items[i];
    NQJSONWriter_writeObjectBegin(writer);
    NQJSONWriter_writeKeyString(writer, "name", component->name[0] != '\0' ? component->name : "[anon]");
    NQJSONWriter_writeKeyString(writer, "kind", component->kind);
    memComponentWriteValues(writer, component, summary.present);
    NQJSONWriter_writeObjectEnd(writer);
  }
  NQJSONWriter_writeArrayEnd(writer);

  NQJSONWriter_writeObjectEnd(writer);

  NQFree(summary.items);
  return responseFinish(writer);
}

/* --------------------------------------------------------------- dispatch */

typedef enum ApiMethod {
  API_PROCESSES,
  API_SAMPLE,
} ApiMethod;

/* processes / sample: one remote command on an existing session, parsed into JSON. */
static int sessionCommandRespond(const NQJSON* root, ApiMethod method, NQJSONWriter* writer)
{
  const char* id = optionalString(root, "session");
  if (id == NULL || id[0] == '\0')
    return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"session\" is required");

  int64_t pid = 0;
  char sampleCommand[512];
  if (method == API_SAMPLE) {
    if (!NQJSON_objectGetInt64(root, "pid", &pid) || pid < 1 || pid > NQ_INT32_MAX)
      return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"pid\" must be a positive integer");
    NQSnprintf(sampleCommand, sizeof(sampleCommand),
               "p=/proc/%lld; "
               "[ -d $p ] || { echo 'Process %lld is not running' >&2; exit 3; }; "
               "echo '@@status'; cat $p/status || exit 4; "
               "echo '@@smaps'; cat $p/smaps || exit 5; "
               "echo '@@meminfo'; cat /proc/meminfo",
               (long long)pid, (long long)pid);
  }

  SshSession* session = sessionAcquire(id);
  if (session == NULL)
    return responseJsonError(writer, NQ_HTTP_NOT_FOUND, "SSH session expired or not found, connect again");

  char* listCommand = NULL;
  if (method == API_PROCESSES && (listCommand = processesCommand()) == NULL) {
    sessionRelease(session);
    return responseJsonError(writer, NQ_HTTP_INTERNAL_SERVER_ERROR, "Out of memory");
  }

  NQTimeMs started = NQGetTimeMs();
  char error[512];
  ExecResult result;
  execResultInit(&result);

  NQMutex_lock(&session->lock);
  bool ok = sshExec(session, method == API_SAMPLE ? sampleCommand : listCommand, &result, error, sizeof(error));
  NQMutex_unlock(&session->lock);
  NQFree(listCommand);

  int status;
  if (!ok) {
    /* A transport failure leaves the session unusable; let the client reconnect. */
    sessionClose(session);
    status = responseJsonError(writer, NQ_HTTP_BAD_GATEWAY, error);
  } else if (result.exitStatus != 0) {
    execFailureMessage(&result, error, sizeof(error));
    status = responseJsonError(writer, NQ_HTTP_PRECONDITION_FAILED, error);
  } else if (method == API_SAMPLE) {
    status = sampleWrite((char*)NQByteBuffer_data(&result.out), (uint64_t)pid, started, writer);
  } else {
    status = processesWrite((char*)NQByteBuffer_data(&result.out), writer);
  }

  execResultFinalize(&result);
  sessionRelease(session);
  return status;
}

static int disconnectRespond(const NQJSON* root, NQJSONWriter* writer)
{
  const char* id = optionalString(root, "session");
  if (id == NULL || id[0] == '\0')
    return responseJsonError(writer, NQ_HTTP_BAD_REQUEST, "\"session\" is required");

  SshSession* session = sessionAcquire(id);
  bool found = session != NULL;
  if (found) {
    sessionClose(session);
    sessionRelease(session);
  }

  NQJSONWriter_writeObjectBegin(writer);
  NQJSONWriter_writeKeyBool(writer, "closed", found);
  NQJSONWriter_writeObjectEnd(writer);
  return responseFinish(writer);
}

/*
 * The endpoint: one POST to SMAPSTRACK_API_URL whose body names the "method"
 * — connect, processes, sample, tree or disconnect — next to its arguments.
 */
static int requestApiHandler(NQWebRequest* request, NQWebResponse* response)
{
  RequestContext* ctx = (RequestContext*)request->userdata;

  NQWebResponse_setHeader(response, NQHTTP_HEADER_CONTENT_TYPE, NQ_MEDIATYPE_APPLICATION_JSON);

  NQJSONWriter writer;
  NQJSONWriter_init(&writer, &responseJsonWrite, response);

  int status = NQ_HTTP_OK;
  NQJSON* root = requestBodyDecode(ctx, &writer, &status);
  if (root == NULL)
    return status;

  sessionsReap(false);

  const char* method = optionalString(root, "method");
  if (method == NULL)
    status = responseJsonError(&writer, NQ_HTTP_BAD_REQUEST, "\"method\" is required");
  else if (NQStrcmp(method, "connect") == 0)
    status = connectRespond(root, &writer);
  else if (NQStrcmp(method, "processes") == 0)
    status = sessionCommandRespond(root, API_PROCESSES, &writer);
  else if (NQStrcmp(method, "sample") == 0)
    status = sessionCommandRespond(root, API_SAMPLE, &writer);
  else if (NQStrcmp(method, "tree") == 0)
    status = treeRespond(root, &writer);
  else if (NQStrcmp(method, "disconnect") == 0)
    status = disconnectRespond(root, &writer);
  else
    status = responseJsonError(&writer, NQ_HTTP_BAD_REQUEST, "Unknown \"method\"");

  NQJSON_release(root);
  return status;
}

static const NQWebRequestOperations kApiOps = {
  .init = requestBodyInit,
  .receive = requestBodyReceive,
  .handler = requestApiHandler,
  .release = requestBodyRelease,
};

static int executorInit(NQWebExecutor* executor, void* data)
{
  NQ_UNUSED_PARAM(data);

  struct WebSmapstrackExecutor* smapstrack = (struct WebSmapstrackExecutor*)executor;

  NQLibraryInfo info;
  int ret = NQLibraryInfoLoad(&info, &executorInit);
  if (ret != 0)
    return ret;

  NQPath* manifest = NQPath_join3(info.filename, "../../" SMAPSTRACK_ASSETS_DIR, NQ_WEBMANIFEST_FILE);
  NQLibraryInfoFinalize(&info);
  if (manifest == NULL) {
    return -NQ_ENOMEM;
  }

  ret = NQWebManifestListenersInit(executor, &smapstrack->manifestListeners, NQPath_characters(manifest));
  NQPath_destroy(manifest);
  if (ret != 0) {
    return ret;
  }

  ret = NQWebExecutor_addRequestListener(&smapstrack->executor, &smapstrack->apiListener, &kApiOps, smapstrack, NQ_HTTP_POST, SMAPSTRACK_API_URL);
  if (ret != 0) {
    NQWebManifestListenersFinalize(&smapstrack->executor, &smapstrack->manifestListeners);
    return ret;
  }

  return ret;
}

static void executorRelease(NQWebExecutor* executor)
{
  struct WebSmapstrackExecutor* smapstrack = (struct WebSmapstrackExecutor*)executor;
  NQWebExecutor_removeRequestListener(&smapstrack->executor, &smapstrack->apiListener);
  NQWebManifestListenersFinalize(&smapstrack->executor, &smapstrack->manifestListeners);
  sessionsReap(true);
}

static struct NQWebExecutorOperations s_executorOps = {
  .name = "smapstrack",
  .init = executorInit,
  .release = executorRelease,
  .size = sizeof(struct WebSmapstrackExecutor),
};

static int moduleInit(NQContext* context)
{
  NQ_UNUSED_PARAM(context);

  int ret = libssh2_init(0);
  if (ret != 0)
    return -NQ_EIO;

  NQWebExecutorRegister(&s_executorOps);
  return 0;
}

static void moduleExit(NQContext* context)
{
  NQ_UNUSED_PARAM(context);

  NQWebExecutorUnregister(&s_executorOps);
  sessionsReap(true);
  libssh2_exit();
}

NQ_MODULE_INIT(moduleInit);
NQ_MODULE_EXIT(moduleExit);
