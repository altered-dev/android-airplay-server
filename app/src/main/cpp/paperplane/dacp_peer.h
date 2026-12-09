/* Store the optional sender control headers on their own RTSP connection. */
#include <strings.h>

static bool
pp_dacp_value(const char *value, bool hexadecimal) {
    if (!value) return false;
    size_t length = strnlen(value, 33);
    if (!length || length > 32) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)value[i];
        if (!(hexadecimal ? isxdigit(c) : isdigit(c))) return false;
    }
    return true;
}

static void
pp_dacp_peer(raop_conn_t *conn) {
    if (!conn->remote || !(conn->remotelen == 4 || conn->remotelen == 16)) return;
    char peer[80] = {0};
    utils_ipaddress_to_string(conn->remotelen, conn->remote, conn->zone_id, peer, sizeof(peer));
    if (!peer[0]) return;

    android_callback_ctx_t *ctx = conn->raop->callbacks.cls;
    JNIEnv *env = NULL;
    jint status = (*ctx->jvm)->GetEnv(ctx->jvm, (void **)&env, JNI_VERSION_1_6);
    bool attach = status == JNI_EDETACHED;
    if (attach && (*ctx->jvm)->AttachCurrentThread(ctx->jvm, &env, NULL) != JNI_OK) return;
    if (!env) return;

    jclass type = (*env)->GetObjectClass(env, ctx->callback_obj);
    jmethodID method = type ? (*env)->GetMethodID(env, type, "onDacpPeer",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V") : NULL;
    if (method && (*env)->PushLocalFrame(env, 3) == JNI_OK) {
        jstring address = (*env)->NewStringUTF(env, peer);
        jstring id = (*env)->NewStringUTF(env, conn->pp_dacp_id);
        jstring remote = (*env)->NewStringUTF(env, conn->pp_active_remote);
        if (address && id && remote && !(*env)->ExceptionCheck(env))
            (*env)->CallVoidMethod(env, ctx->callback_obj, method, address, id, remote);
        (*env)->PopLocalFrame(env, NULL);
    }
    if (type) (*env)->DeleteLocalRef(env, type);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (attach) (*ctx->jvm)->DetachCurrentThread(ctx->jvm);
}

static void
pp_offer_dacp(raop_conn_t *conn, const char *id, const char *remote) {
    if (conn->connection_type != CONNECTION_TYPE_RAOP &&
        conn->connection_type != CONNECTION_TYPE_AIRPLAY) return;
    bool changed = false;
    if (pp_dacp_value(id, true) && strcasecmp(conn->pp_dacp_id, id)) {
        if (conn->pp_dacp_id[0]) conn->pp_active_remote[0] = 0;
        strcpy(conn->pp_dacp_id, id);
        changed = true;
    }
    if (pp_dacp_value(remote, false) && strcmp(conn->pp_active_remote, remote)) {
        strcpy(conn->pp_active_remote, remote);
        changed = true;
    }
    if (!changed || !conn->pp_dacp_id[0] || !conn->pp_active_remote[0]) return;

    /* RAOP can announce the pair before verification or on a second socket.
     * Android holds it by peer until that sender has authenticated. */
    if (conn->connection_type == CONNECTION_TYPE_RAOP) pp_dacp_peer(conn);
    else if (conn->raop->callbacks.audio_remote_control_id)
        conn->raop->callbacks.audio_remote_control_id(conn->raop->callbacks.cls,
            conn->pp_dacp_id, conn->pp_active_remote);
}
