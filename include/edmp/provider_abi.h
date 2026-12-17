#ifndef EDMP_PROVIDER_ABI_H
#define EDMP_PROVIDER_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EDMP_PROVIDER_ABI_VERSION 1u

/* Opaque handle to a provider instance (owned by the provider crate) */
typedef struct EdmpProviderHandle EdmpProviderHandle;

/* Fixed-width result code for all C-ABI calls (Rust: #[repr(transparent)] struct(u32)) */
typedef uint32_t EdmpProviderResult;
#define EDMP_PROVIDER_OK                    0u
#define EDMP_PROVIDER_ERR_INVALID_ARG       1u
#define EDMP_PROVIDER_ERR_UNSUPPORTED       2u
#define EDMP_PROVIDER_ERR_NOT_AUTHENTICATED 3u
#define EDMP_PROVIDER_ERR_NETWORK           4u
#define EDMP_PROVIDER_ERR_RATE_LIMITED      5u
#define EDMP_PROVIDER_ERR_AUTH_EXPIRED      6u
#define EDMP_PROVIDER_ERR_PANICKED          7u
#define EDMP_PROVIDER_ERR_SHUTTING_DOWN     8u
#define EDMP_PROVIDER_ERR_INTERNAL          9u
#define EDMP_PROVIDER_ERR_TIMEOUT           10u

/* 64-bit capability bitmask (aligned with C++ ProviderCapabilities) */
typedef uint64_t EdmpProviderCapabilities;
#define EDMP_CAP_SUPPORTS_SEEK           (1ULL << 0)
#define EDMP_CAP_SUPPORTS_QUEUE_EDIT     (1ULL << 1)
#define EDMP_CAP_SUPPORTS_SEARCH         (1ULL << 2)
#define EDMP_CAP_SUPPORTS_LIBRARY        (1ULL << 3)
#define EDMP_CAP_SUPPORTS_LYRICS         (1ULL << 4)
#define EDMP_CAP_SUPPORTS_ARTWORK        (1ULL << 5)
#define EDMP_CAP_SUPPORTS_LIKES          (1ULL << 6)
#define EDMP_CAP_SUPPORTS_SPONSORBLOCK   (1ULL << 7)
#define EDMP_CAP_SUPPORTS_EQ             (1ULL << 8)
#define EDMP_CAP_SUPPORTS_OFFLINE_CACHE  (1ULL << 9)
#define EDMP_CAP_SUPPORTS_CONNECT_DEVICE (1ULL << 10)

/* Fixed-width enum constants */
#define EDMP_REPEAT_OFF 0u
#define EDMP_REPEAT_ALL 1u
#define EDMP_REPEAT_ONE 2u

#define EDMP_LIKE_NONE     0u
#define EDMP_LIKE_LIKED    1u
#define EDMP_LIKE_DISLIKED 2u

#define EDMP_AUTH_UNAUTHENTICATED     0u
#define EDMP_AUTH_PENDING_DEVICE_CODE 1u
#define EDMP_AUTH_PENDING_LOOPBACK    2u
#define EDMP_AUTH_PENDING_TOKEN_INPUT 3u
#define EDMP_AUTH_AUTHENTICATED       4u
#define EDMP_AUTH_EXPIRED             5u
#define EDMP_AUTH_ERROR               6u

#define EDMP_AUTH_METHOD_AUTO         0u
#define EDMP_AUTH_METHOD_DEVICE_CODE  1u
#define EDMP_AUTH_METHOD_LOOPBACK     2u
#define EDMP_AUTH_METHOD_MANUAL_TOKEN 3u

#define EDMP_SEARCH_FILTER_ALL       0u
#define EDMP_SEARCH_FILTER_TRACKS    1u
#define EDMP_SEARCH_FILTER_ALBUMS    2u
#define EDMP_SEARCH_FILTER_ARTISTS   3u
#define EDMP_SEARCH_FILTER_PLAYLISTS 4u

#define EDMP_BROWSE_SECTION_HOME      0u
#define EDMP_BROWSE_SECTION_LIBRARY   1u
#define EDMP_BROWSE_SECTION_PLAYLISTS 2u
#define EDMP_BROWSE_SECTION_LIKED     3u
#define EDMP_BROWSE_SECTION_CUSTOM    4u

#define EDMP_ITEM_TRACK    0u
#define EDMP_ITEM_ALBUM    1u
#define EDMP_ITEM_ARTIST   2u
#define EDMP_ITEM_PLAYLIST 3u
#define EDMP_ITEM_SECTION  4u

#define EDMP_ARTWORK_NONE  0u
#define EDMP_ARTWORK_PNG   1u
#define EDMP_ARTWORK_JPEG  2u
#define EDMP_ARTWORK_RGBA8 3u

#define EDMP_LOG_TRACE 0u
#define EDMP_LOG_DEBUG 1u
#define EDMP_LOG_INFO  2u
#define EDMP_LOG_WARN  3u
#define EDMP_LOG_ERROR 4u

#define EDMP_SETTING_BOOL   0u
#define EDMP_SETTING_INT    1u
#define EDMP_SETTING_FLOAT  2u
#define EDMP_SETTING_ENUM   3u
#define EDMP_SETTING_STRING 4u

#define EDMP_CMD_PLAY              0u
#define EDMP_CMD_PAUSE             1u
#define EDMP_CMD_PLAY_PAUSE        2u
#define EDMP_CMD_STOP              3u
#define EDMP_CMD_NEXT              4u
#define EDMP_CMD_PREV              5u
#define EDMP_CMD_SEEK_MS           6u   /* arg_u64 = position_ms */
#define EDMP_CMD_SET_VOLUME        7u   /* arg_f32 = [0.0..1.0] (only with SupportsConnectDevice) */
#define EDMP_CMD_SET_REPEAT        8u   /* arg_u32_a = EDMP_REPEAT_* */
#define EDMP_CMD_SET_SHUFFLE       9u   /* arg_u32_a = 0 | 1 */
#define EDMP_CMD_SET_LIKE          10u  /* arg_u32_a = EDMP_LIKE_* */
#define EDMP_CMD_PLAY_QUEUE_INDEX  11u  /* arg_u32_a = index */
#define EDMP_CMD_REMOVE_QUEUE_ITEM 12u  /* arg_u32_a = index */
#define EDMP_CMD_MOVE_QUEUE_ITEM   13u  /* arg_u32_a = from_index, arg_u32_b = to_index */
#define EDMP_CMD_CLEAR_QUEUE       14u
#define EDMP_CMD_ENQUEUE_TRACK     15u  /* str_arg_a = item_id, arg_u32_a = play_next (0|1) */
#define EDMP_CMD_SEARCH            16u  /* str_arg_a = query_utf8, arg_u32_a = EDMP_SEARCH_FILTER_*, request_generation */
#define EDMP_CMD_BROWSE            17u  /* arg_u32_a = EDMP_BROWSE_SECTION_*, str_arg_a = custom_section_id, str_arg_b = continuation_token, request_generation */
#define EDMP_CMD_PLAY_CATALOG_ITEM 18u  /* str_arg_a = item_id, arg_u32_a = EDMP_ITEM_* */
#define EDMP_CMD_BEGIN_AUTH        19u  /* arg_u32_a = EDMP_AUTH_METHOD_* */
#define EDMP_CMD_CANCEL_AUTH       20u
#define EDMP_CMD_SUBMIT_TOKEN      21u  /* str_arg_a = token_utf8 (NEVER log!) */
#define EDMP_CMD_LOGOUT            22u
#define EDMP_CMD_APPLY_SETTING     23u  /* str_arg_a = setting_key, str_arg_b = value_utf8 */

/* Static provider metadata (all const char* have 'static lifetime) */
typedef struct EdmpProviderInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* id;                 /* "ytm", "spotify", "apple_music" */
    const char* display_name;       /* "YouTube Music", "Spotify", "Apple Music" */
    const char* version;            /* SemVer, e.g. "0.1.0" */
    EdmpProviderCapabilities capabilities_mask;
} EdmpProviderInfo;

/* Provider initialization configuration (passed by host to create()) */
typedef struct EdmpProviderInitConfig {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* data_dir_utf8;      /* "%APPDATA%\\EDMP\\providers\\<id>" */
    const char* locale_utf8;        /* e.g. "uk-UA" or "en-US" (nullable) */
    uint32_t is_wine_or_proton;     /* 1 if wine_get_version detected, else 0 */
    uint32_t reserved;
} EdmpProviderInitConfig;

/* Shared in-process SPSC audio ring descriptor (owned by C++ EdmpEngine) */
typedef struct EdmpSpscRingDesc {
    uint32_t struct_size;
    uint32_t abi_version;
    void* header;                   /* AudioRingHeader* (192 bytes, alignas(64)) */
    float* samples;                 /* capacity_frames * channels interleaved float32 */
    uint32_t capacity_frames;       /* power of two (default 16384) */
    uint32_t channels;              /* strictly 2 (interleaved stereo L, R) */
    uint32_t initial_sample_rate;   /* 48000 Hz */
    uint32_t reserved;
} EdmpSpscRingDesc;

/* Public current track metadata (NEVER contains tokens or signed URLs) */
typedef struct EdmpTrackMetadata {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* track_id;           /* UTF-8, nullable */
    const char* title;              /* UTF-8, nullable */
    const char* artist;             /* UTF-8, nullable */
    const char* album;              /* UTF-8, nullable */
    const char* artwork_id;         /* opaque cache key, nullable */
    uint64_t duration_ms;
    uint64_t generation;            /* monotonically increases on track change */
} EdmpTrackMetadata;

/* Playback state (40 bytes, zero implicit padding) */
typedef struct EdmpPlaybackState {
    uint32_t struct_size;           /* offset 0 */
    uint32_t abi_version;           /* offset 4 */
    uint64_t position_ms;           /* offset 8 */
    uint64_t duration_ms;           /* offset 16 */
    uint8_t is_playing;             /* offset 24 (0 | 1) */
    uint8_t repeat_mode;            /* offset 25 (EDMP_REPEAT_*) */
    uint8_t shuffle;                /* offset 26 (0 | 1) */
    uint8_t like_status;            /* offset 27 (EDMP_LIKE_*) */
    float volume;                   /* offset 28 ([0.0..1.0], ignored without SupportsConnectDevice) */
    uint64_t generation;            /* offset 32 */
} EdmpPlaybackState;

/* Queue item entry */
typedef struct EdmpQueueItem {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t index;
    uint32_t is_current;            /* 0 | 1 */
    const char* item_id;            /* UTF-8 */
    const char* title;              /* UTF-8 */
    const char* artist;             /* UTF-8 */
    const char* album;              /* UTF-8, nullable */
    uint64_t duration_ms;
} EdmpQueueItem;

/* Search or browse item entry (Home / Library / Playlist) */
typedef struct EdmpSearchItem {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t kind;                  /* EDMP_ITEM_* */
    uint32_t reserved;
    const char* item_id;            /* UTF-8 */
    const char* title;              /* UTF-8 */
    const char* subtitle;           /* UTF-8 (artist / description), nullable */
    uint64_t duration_ms;
} EdmpSearchItem;

/* Provider authentication state */
typedef struct EdmpAuthState {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t status;                /* EDMP_AUTH_* */
    uint32_t expires_in_sec;        /* for PendingDeviceCode / PendingLoopback */
    const char* verification_uri;   /* public browser URL (no secrets!), nullable */
    const char* user_code;          /* short user-facing code, nullable */
    const char* account_label;      /* display name / email, nullable */
    const char* error_message;      /* human-readable error without tokens, nullable */
} EdmpAuthState;

/* Lyric line entry (synced or plain) */
typedef struct EdmpLyricLine {
    uint32_t struct_size;
    uint32_t abi_version;
    uint64_t time_ms;               /* 0 if unsynced */
    const char* text_utf8;          /* UTF-8 */
} EdmpLyricLine;

typedef struct EdmpLyricsPayload {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t is_synced;             /* 0 | 1 */
    uint32_t line_count;
    uint32_t line_stride;           /* sizeof(EdmpLyricLine) for safe byte-stride iteration */
    uint32_t reserved;
    const EdmpLyricLine* lines;     /* array of length line_count (borrowed during callback) */
    const char* source_attribution; /* e.g. "LRCLIB" / "Provider", nullable */
    uint64_t generation;            /* rejects stale lyrics on track change */
} EdmpLyricsPayload;

typedef struct EdmpArtworkPayload {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t format;                /* EDMP_ARTWORK_* */
    uint32_t width;                 /* >0 for RGBA8, optional for PNG/JPEG */
    uint32_t height;
    uint32_t reserved;
    const uint8_t* data;            /* borrowed during callback */
    size_t data_len;
    uint64_t generation;
} EdmpArtworkPayload;

/* Provider-specific setting descriptor (for capability-driven UI) */
typedef struct EdmpSettingDesc {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t type;                  /* EDMP_SETTING_* */
    uint32_t requires_restart;      /* 0 | 1 */
    const char* key;                /* stable key, e.g. "audio_quality" */
    const char* label;              /* UI label */
    const char* current_value_utf8; /* serialized value ("true", "320", "high") */
    float min_value;                /* for INT/FLOAT */
    float max_value;                /* for INT/FLOAT */
    uint32_t enum_count;            /* for ENUM */
    uint32_t reserved;
    const char* const* enum_labels; /* array of length enum_count, nullable */
} EdmpSettingDesc;

/* Command sent from C++ host to provider */
typedef struct EdmpCommand {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t type;                  /* EDMP_CMD_* */
    uint32_t arg_u32_a;
    uint32_t arg_u32_b;
    uint32_t reserved;
    uint64_t arg_u64;
    uint64_t request_generation;    /* echoed in on_search_results / on_browse_results */
    float arg_f32;
    uint32_t pad0;
    const char* str_arg_a;          /* borrowed UTF-8 during send_command, nullable */
    const char* str_arg_b;          /* borrowed UTF-8 during send_command, nullable */
} EdmpCommand;

/* Thread-safe callbacks from Rust provider to C++ host (NEVER called on Wwise RT thread).
 * user_data points to an immortal (process-lifetime) CallbackGate { atomic<bool> alive; ... }. */
typedef struct EdmpHostCallbacks {
    uint32_t struct_size;
    uint32_t abi_version;
    void* user_data;

    /* Returns Unix epoch milliseconds in the same time domain as AudioEngineSharedState::current_time_ms. */
    uint64_t (*now_epoch_ms)(void* user_data);

    void (*on_playback_state)(void* user_data, const EdmpPlaybackState* state);
    void (*on_metadata)(void* user_data, const EdmpTrackMetadata* meta);
    void (*on_queue)(void* user_data, const EdmpQueueItem* items, uint32_t count,
                     uint32_t item_stride, uint64_t queue_generation);
    void (*on_search_results)(void* user_data, const EdmpSearchItem* items, uint32_t count,
                              uint32_t item_stride, const char* continuation_token_utf8,
                              uint64_t request_generation);
    void (*on_browse_results)(void* user_data, const EdmpSearchItem* items, uint32_t count,
                              uint32_t item_stride, const char* continuation_token_utf8,
                              uint64_t request_generation);
    void (*on_auth_state)(void* user_data, const EdmpAuthState* auth);
    void (*on_lyrics)(void* user_data, const EdmpLyricsPayload* lyrics);
    void (*on_artwork)(void* user_data, const EdmpArtworkPayload* artwork);
    void (*on_log)(void* user_data, uint32_t level, const char* message_utf8);
} EdmpHostCallbacks;

/* Provider virtual function table */
typedef struct EdmpProviderVTable {
    uint32_t struct_size;
    uint32_t abi_version;

    /* Returns static provider metadata (may be called before create()).
     * Host MUST pre-fill out_info->struct_size and out_info->abi_version before calling. */
    EdmpProviderResult (*get_info)(EdmpProviderInfo* out_info);

    /* Creates provider instance and starts background Tokio runtime (Non-RT). */
    EdmpProviderResult (*create)(const EdmpProviderInitConfig* config,
                                 const EdmpHostCallbacks* callbacks,
                                 EdmpProviderHandle** out_handle);

    /* Grants exclusive write access to the shared SPSC audio ring. */
    EdmpProviderResult (*attach_ring)(EdmpProviderHandle* handle,
                                      const EdmpSpscRingDesc* ring);

    /* Revokes write access to the SPSC audio ring. Must wait for current push cycle
     * (bounded wait <= 200 ms). Returns EDMP_PROVIDER_ERR_TIMEOUT if hung; host must
     * quarantine the old ring and NEVER reuse it. */
    EdmpProviderResult (*detach_ring)(EdmpProviderHandle* handle);

    /* Non-blocking command dispatch (UI thread, < 1 ms: enqueue into bounded async channel). */
    EdmpProviderResult (*send_command)(EdmpProviderHandle* handle,
                                       const EdmpCommand* cmd);

    /* Synchronously invokes visitor for each setting from local cache (< 1 ms). */
    EdmpProviderResult (*enumerate_settings)(
        EdmpProviderHandle* handle,
        void (*visitor)(void* ctx, const EdmpSettingDesc* desc),
        void* ctx);

    /* Destroys provider instance.
     * process_terminating == 0: graceful shutdown (detach ring, shutdown Tokio <= 1500 ms, drop handle).
     * process_terminating != 0: DLL_PROCESS_DETACH fast-path (NO Box::from_raw, NO join(),
     *                           NO mutexes or disk I/O - atomic stop flag via &*handle only). */
    EdmpProviderResult (*destroy)(EdmpProviderHandle* handle,
                                  uint32_t process_terminating);
} EdmpProviderVTable;

/* Static Rust provider entry points (trivially panic-free, return 'static vtable) */
const EdmpProviderVTable* edmp_provider_ytm_get_vtable(void);
const EdmpProviderVTable* edmp_provider_spotify_get_vtable(void);
const EdmpProviderVTable* edmp_provider_apple_get_vtable(void);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif  /* EDMP_PROVIDER_ABI_H */
