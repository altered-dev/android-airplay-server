/* Included by the HTTP handler after the pinned UxPlay headers. */
#include <android/log.h>
#include <sys/system_properties.h>

/* The upstream callback logs the entire request URL before passing it to this same listener. */
static void
pp_video_play(raop_t *raop, const char *location, float start_position) {
    android_callback_ctx_t *ctx = raop->callbacks.cls;
    if (!ctx || !location) return;
    pthread_mutex_lock(&ctx->playback_info_lock);
    ctx->play_ready = 0;
    pthread_mutex_unlock(&ctx->playback_info_lock);
    android_callbacks_update_playback_info(ctx, start_position, 0.0, 0.0f, 0);

    JNIEnv *env = NULL;
    jint status = (*ctx->jvm)->GetEnv(ctx->jvm, (void **)&env, JNI_VERSION_1_6);
    const bool attach = status == JNI_EDETACHED;
    if (attach && (*ctx->jvm)->AttachCurrentThread(ctx->jvm, &env, NULL) != JNI_OK) return;
    if (env && !(*env)->ExceptionCheck(env)) {
        jstring url = (*env)->NewStringUTF(env, location);
        if (url) {
            (*env)->CallVoidMethod(env, ctx->callback_obj, ctx->on_video_play, url, (jfloat)start_position);
            (*env)->DeleteLocalRef(env, url);
        }
    }
    if (attach) (*ctx->jvm)->DetachCurrentThread(ctx->jvm);
}

static bool trace_video_fields(void) {
    char level[PROP_VALUE_MAX] = "";
    __system_property_get("log.tag.PaperplaneFields",level);
    return !strcmp(level,"DEBUG");
}
static void
copy_sender_title(char *out, const char *text, size_t length) {
    if (!text || !length || length > 32 * 1024 || memchr(text, 0, length)) return;
    if (length > PAPERPLANE_TITLE_MAX) {
        length = PAPERPLANE_TITLE_MAX;
        while (length && (((unsigned char)text[length] & 0xc0) == 0x80)) --length;
    }
    memcpy(out, text, length);
    out[length] = '\0';
}

static void
read_title_string(char *out, plist_t node) {
    if (!PLIST_IS_STRING(node)) return;
    uint64_t length = 0;
    const char *text = plist_get_string_ptr(node, &length);
    if (length <= 32 * 1024) copy_sender_title(out, text, (size_t)length);
}

static bool
title_key(const char *key) {
    return !strcasecmp(key, "Content-Title") || !strcasecmp(key, "title") || !strcmp(key, "itemName");
}

typedef struct {
    char show[513], episode[513], title[513], subtitle[513], season[16], number[16];
} episode_fields;

static void read_episode_number(char *out, plist_t node) {
    if (*out) return;
    uint64_t number = 0;
    if (PLIST_IS_UINT(node)) plist_get_uint_val(node, &number);
    else if (PLIST_IS_STRING(node)) {
        uint64_t length = 0;
        const char *s = plist_get_string_ptr(node, &length);
        if (!s || !length || length > 5 || strspn(s, "0123456789") != length) return;
        number = strtoul(s, NULL, 10);
    } else return;
    if (number <= 99999) snprintf(out, 16, "%u", (unsigned)number);
}

static void read_episode_field(episode_fields *f, const char *key, plist_t node) {
    char *dest = NULL;
    if (title_key(key) || !strcmp(key, "common/title") || !strcmp(key, "©nam")) dest = f->title;
    else if (!strcmp(key,"seriesName") || !strcmp(key,"showName") || !strcmp(key,"tvsh")) dest = f->show;
    else if (!strcmp(key,"episodeName") || !strcmp(key,"episodeTitle")) dest = f->episode;
    else if (!strcasecmp(key,"subtitle") || !strcmp(key,"itsk/©st3")) dest = f->subtitle;
    else if (!strcmp(key,"seasonNumber") || !strcmp(key,"tvsn")) read_episode_number(f->season, node);
    else if (!strcmp(key,"episodeNumber") || !strcmp(key,"tves")) read_episode_number(f->number, node);
    if (dest && !*dest) read_title_string(dest, node);
}

static bool video_metadata_container(const char *key) {
    return !strcmp(key,"metadata") || !strcmp(key,"nowPlayingInfo") || !strcmp(key,"itemMetadata") ||
           !strcmp(key,"externalMetadata") || !strcmp(key,"contentInfo");
}

static void read_episode_fields(episode_fields *f, plist_t node, int depth, unsigned *budget) {
    if (!node || depth > 4 || !*budget) return;
    --*budget;
    if (PLIST_IS_ARRAY(node)) {
        unsigned count = plist_array_get_size(node);
        for (unsigned i = 0; i < count && *budget; ++i)
            read_episode_fields(f, plist_array_get_item(node, i), depth + 1, budget);
    } else if (PLIST_IS_DICT(node)) {
        const char *idKeys[] = {"identifier", "commonKey", "key"};
        for (unsigned i = 0; i < 3; ++i) {
            plist_t id = plist_dict_get_item(node, idKeys[i]);
            if (!PLIST_IS_STRING(id)) continue;
            uint64_t length = 0;
            const char *key = plist_get_string_ptr(id, &length);
            if (key && length < 80) read_episode_field(f, key, plist_dict_get_item(node, "value"));
        }
        plist_dict_iter it = NULL;
        plist_dict_new_iter(node, &it);
        while (it && *budget) {
            char *key = NULL;
            plist_t val = NULL;
            plist_dict_next_item(node, it, &key, &val);
            if (!key) break;
            --*budget;
            if (trace_video_fields() &&
                strlen(key) <= 48 && strspn(key,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-") == strlen(key))
                __android_log_print(ANDROID_LOG_DEBUG,"PaperplaneFields","field %s type %d",key,(int)plist_get_node_type(val));
            if (video_metadata_container(key)) read_episode_fields(f, val, depth + 1, budget);
            else read_episode_field(f, key, val);
            plist_mem_free(key);
        }
        free(it);
    }
}

static void
read_video_title(char *out, plist_t root) {
    episode_fields f = {0};
    unsigned budget = 256;
    read_episode_fields(&f, root, 0, &budget);
    char season[32] = "", number[32] = "", label[2200] = "";
    if (*f.season) snprintf(season, sizeof(season), "%s сезон", f.season);
    if (*f.number) snprintf(number, sizeof(number), "%s серия", f.number);
    const char *parts[] = {*f.show ? f.show : f.title, season, number, *f.episode ? f.episode : f.title, f.subtitle};
    for (unsigned i = 0; i < 5; ++i) {
        if (!*parts[i]) continue;
        bool duplicate = false;
        for (unsigned j = 0; j < i; ++j) if (!strcmp(parts[i], parts[j])) duplicate = true;
        if (!duplicate) {
            size_t used = strlen(label);
            snprintf(label + used, sizeof(label) - used, "%s%s", used ? " · " : "", parts[i]);
        }
    }
    copy_sender_title(out, label, strlen(label));
}

/* Android already copies this DMAP record into a Java byte array synchronously. */
static void
send_video_title(raop_t *raop, airplay_video_t *video) {
    char bundle[PAPERPLANE_BUNDLE_BUFFER];
    get_video_bundle(video, bundle);
    pp_client_bundle_event(raop, "onVideoSourceApp", bundle);
    unsigned char data[8 + PAPERPLANE_TITLE_MAX + 1] = {'p', 'p', 'v', 't', 0, 0, 0, 0};
    get_video_title(video, (char *)data + 8);
    size_t size = strlen((const char *)data + 8);
    if (!size || !raop->callbacks.audio_set_metadata) return;
    data[6] = (unsigned char)(size >> 8);
    data[7] = (unsigned char)size;
    raop->callbacks.audio_set_metadata(raop->callbacks.cls, data, (int)size + 8);
}

static bool
handle_video_title_property(raop_conn_t *conn, http_request_t *request, const char *property,
                            airplay_video_t *video) {
    if (trace_video_fields() &&
        strlen(property) <= 48 && strspn(property,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-") == strlen(property))
        __android_log_print(ANDROID_LOG_DEBUG,"PaperplaneFields","property %s",property);
    bool single_title = title_key(property);
    if (!single_title && !video_metadata_container(property)) return false;
    if (!video) return true;
    const char *sender = http_request_get_header(request, "X-Apple-Session-ID");
    const char *active = get_apple_session_id(video);
    raop_t *raop = conn->raop;
    if (sender ? (!active || strcmp(sender, active)) : raop->video_play_conn != conn) return true;
    int size = 0;
    const char *body = http_request_get_data(request, &size);
    if (!body || size <= 0 || size > 1024 * 1024) return true;
    plist_t root = NULL;
    plist_from_memory(body, (uint32_t)size, &root, NULL);
    if (!root) return true;
    plist_t value = PLIST_IS_DICT(root) ? plist_dict_get_item(root, "value") : NULL;
    char title[PAPERPLANE_TITLE_MAX + 1] = {0};
    if (single_title) read_title_string(title, value ? value : root);
    else read_video_title(title, value ? value : root);
    if (title[0]) {
        set_video_title(video, title);
        if (raop->video_play_conn) send_video_title(raop, video);
    }
    plist_free(root);
    return true;
}
