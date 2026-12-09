/* Included only in the shim's raop.c. No private labels travel over sender-controlled DMAP. */
#include <arpa/inet.h>
#include <ctype.h>
#include "utils.h"
#include "android_raop_callbacks.h"

static void
pp_client_string(raop_t *raop, const char *method, const uint16_t *chars, size_t length) {
    android_callback_ctx_t *ctx = raop->callbacks.cls;
    JNIEnv *env = NULL;
    jint status = (*ctx->jvm)->GetEnv(ctx->jvm, (void **)&env, JNI_VERSION_1_6);
    bool attach = status == JNI_EDETACHED;
    if (attach && (*ctx->jvm)->AttachCurrentThread(ctx->jvm, &env, NULL) != JNI_OK) return;
    if (!env) return;
    if (!(*env)->ExceptionCheck(env)) {
        jclass type = (*env)->GetObjectClass(env, ctx->callback_obj);
        jmethodID id = type ? (*env)->GetMethodID(env, type, method, "(Ljava/lang/String;)V") : NULL;
        if (id) {
            jstring value = (*env)->NewString(env, chars, (jsize)length);
            if (value) {
                (*env)->CallVoidMethod(env, ctx->callback_obj, id, value);
                (*env)->DeleteLocalRef(env, value);
            }
        }
        if (type) (*env)->DeleteLocalRef(env, type);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    if (attach) (*ctx->jvm)->DetachCurrentThread(ctx->jvm);
}

static void
pp_sender_event(raop_conn_t *conn, const char *method, const uint16_t *chars, size_t length) {
    if (!conn->paperplane_verified || conn->connection_type != CONNECTION_TYPE_RAOP || !length) return;
    pp_client_string(conn->raop, method, chars, length);
}

/* UTF-16, not modified UTF-8: real room/device names include emoji and non-Latin text. */
static size_t
pp_sender_label(const char *input, uint16_t output[80]) {
    if (!input) return 0;
    while (*input == ' ' || *input == '\t') ++input;
    size_t length = strnlen(input, 1025);
    if (!length || length > 1024) return 0;
    while (length && (input[length-1] == ' ' || input[length-1] == '\t')) --length;
    if (!length) return 0;
    /* Never display addresses, opaque hardware IDs or UUIDs as a device name. */
    bool digits = true, hex = true;
    size_t digit_count = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)input[i];
        digits = digits && (isdigit(c) || c == '.');
        hex = hex && (isxdigit(c) || c == '-' || c == ':');
        if (isxdigit(c)) ++digit_count;
    }
    if (digits || (hex && digit_count >= 12)) return 0;
    char addr[128];
    unsigned char parsed[16];
    if (length < sizeof(addr)) {
        memcpy(addr, input, length);
        addr[length] = 0;
        char *scope = strchr(addr, '%');
        if (scope) *scope = 0;
        if (inet_pton(AF_INET6, addr, parsed) == 1) return 0;
    }
    size_t used = 0;
    for (size_t i = 0; i < length;) {
        uint32_t c = (unsigned char)input[i++];
        if (c >= 0x80) {
            unsigned int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
            if (c < 0xc2 || c > 0xf4 || more > length-i) return 0;
            c &= (1U << (6-more)) - 1;
            for (unsigned int n = 0; n < more; ++n) {
                unsigned char b = (unsigned char)input[i++];
                if ((b & 0xc0) != 0x80) return 0;
                c = (c << 6) | (b & 0x3f);
            }
            if ((more == 2 && c < 0x800) || (more == 3 && c < 0x10000) ||
                c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return 0;
        }
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || (c >= 0x2028 && c <= 0x202e) ||
            (c >= 0x2066 && c <= 0x2069) || c == 0x200e || c == 0x200f) return 0;
        if (used + (c > 0xffff ? 2 : 1) > 80) break;
        if (c > 0xffff) {
            c -= 0x10000;
            output[used++] = (uint16_t)(0xd800 + (c >> 10));
            c = 0xdc00 + (c & 0x3ff);
        }
        output[used++] = (uint16_t)c;
    }
    return used;
}

static const char *
pp_model_family(const char *model) {
    if (!model) return NULL;
    if (!strncmp(model, "iPhone", 6)) return "iPhone";
    if (!strncmp(model, "iPad", 4)) return "iPad";
    if (!strncmp(model, "iPod", 4)) return "iPod";
    if (!strncmp(model, "Mac", 3) || !strncmp(model, "iMac", 4)) return "Mac";
    if (!strncmp(model, "AppleTV", 7)) return "Apple TV";
    return NULL;
}

static void
pp_send_known_label(raop_conn_t *conn) {
    pp_sender_event(conn, conn->pp_name_rank == 1 ? "onSenderModel" : "onSenderName",
                    conn->pp_name, conn->pp_name_len);
}

static void
pp_offer_name(raop_conn_t *conn, const char *text, unsigned rank) {
    if (conn->connection_type != CONNECTION_TYPE_RAOP || rank < conn->pp_name_rank) return;
    uint16_t next[80];
    size_t n = pp_sender_label(text, next);
    if (!n || (rank == conn->pp_name_rank && n == conn->pp_name_len &&
               !memcmp(conn->pp_name, next, n * sizeof(*next)))) return;
    memcpy(conn->pp_name, next, n * sizeof(*next));
    conn->pp_name_len = n;
    conn->pp_name_rank = rank;
    pp_send_known_label(conn);
}

static void
pp_device_identity(raop_conn_t *conn) {
    if (!conn->paperplane_verified || conn->connection_type != CONNECTION_TYPE_RAOP ||
        !conn->pp_client_key[0] || !conn->remote || (conn->remotelen != 4 && conn->remotelen != 16)) return;
    char address[80] = {0}, message[160];
    utils_ipaddress_to_string(conn->remotelen, conn->remote, conn->zone_id, address, sizeof(address));
    int n = snprintf(message, sizeof(message), "%s|%s|%s", address, conn->pp_client_key,
                     conn->pp_platform ? conn->pp_platform : "");
    if (n <= 0 || (size_t)n >= sizeof(message)) return;
    uint16_t chars[160];
    for (int i = 0; i < n; ++i) chars[i] = (uint8_t)message[i];
    pp_sender_event(conn, "onVerifiedDevice", chars, n);
}

static void
pp_fresh_pairing(raop_conn_t *conn) {
    uint16_t chars[48];
    size_t n = strnlen(conn->pp_client_key, sizeof(conn->pp_client_key));
    if (!n || n >= sizeof(conn->pp_client_key)) return;
    for (size_t i = 0; i < n; ++i) chars[i] = (uint8_t)conn->pp_client_key[i];
    pp_client_string(conn->raop, "onDevicePaired", chars, n);
}

/* Preserve the native PIN policy, including its registration check. A forgotten
 * registration cannot resume until a successful fresh PIN pairing clears it. */
static bool
pp_resume_allowed(raop_conn_t *conn) {
    if (!conn->raop->use_pin) return true;
    android_callback_ctx_t *ctx = conn->raop->callbacks.cls;
    JNIEnv *env = NULL;
    jint status = (*ctx->jvm)->GetEnv(ctx->jvm, (void **)&env, JNI_VERSION_1_6);
    bool attach = status == JNI_EDETACHED;
    if (attach && (*ctx->jvm)->AttachCurrentThread(ctx->jvm, &env, NULL) != JNI_OK) return false;
    if (!env) return false;
    jclass type = (*env)->GetObjectClass(env, ctx->callback_obj);
    jmethodID method = type ? (*env)->GetMethodID(env, type, "canResumeDevice", "(Ljava/lang/String;)Z") : NULL;
    jstring key = method ? (*env)->NewStringUTF(env, conn->pp_client_key) : NULL;
    bool allowed = key && (*env)->CallBooleanMethod(env, ctx->callback_obj, method, key);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); allowed = false; }
    if (key) (*env)->DeleteLocalRef(env, key);
    if (type) (*env)->DeleteLocalRef(env, type);
    if (attach) (*ctx->jvm)->DetachCurrentThread(ctx->jvm);
    return allowed;
}

static void
pp_sender_verified(raop_conn_t *conn) {
    if (conn->connection_type != CONNECTION_TYPE_RAOP || !conn->remote) return;
    char text[80] = {0};
    if (conn->remotelen == 4 || conn->remotelen == 16) {
        utils_ipaddress_to_string(conn->remotelen, conn->remote, conn->zone_id, text, sizeof(text));
        uint16_t value[80];
        size_t n = strlen(text);
        for (size_t i=0; i<n; ++i) value[i] = (uint8_t)text[i];
        pp_sender_event(conn, "onSenderAddress", value, n);
    }
    pp_device_identity(conn);
    pp_send_known_label(conn);
}

static void
pp_read_client_bundle(plist_t root, char out[81]) {
    if (!PLIST_IS_DICT(root)) return;
    plist_t value = plist_dict_get_item(root, "clientBundleID");
    if (!PLIST_IS_STRING(value)) return;
    uint64_t length = 0;
    const char *name = plist_get_string_ptr(value, &length);
    if (!name || !length || length > 80 || memchr(name, 0, (size_t)length)) return;
    memcpy(out, name, (size_t)length);
    out[length] = '\0';
}

static void
pp_client_bundle_event(raop_t *raop, const char *method, const char *bundle) {
    uint16_t chars[80];
    size_t length = pp_sender_label(bundle, chars);
    pp_client_string(raop, method, chars, length);
}

static void
pp_audio_client_bundle(raop_conn_t *conn, plist_t root) {
    if (!conn->paperplane_verified || conn->connection_type != CONNECTION_TYPE_RAOP) return;
    char bundle[81] = {0};
    pp_read_client_bundle(root, bundle);
    pp_client_bundle_event(conn->raop, "onAudioSourceApp", bundle);
}
