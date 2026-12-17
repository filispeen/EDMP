# Специфікація версіонованого C-ABI v1 для вбудованих Rust-провайдерів EDMP

- **Статус:** Специфікація інтерфейсу (готова до перенесення в `include/edmp/provider_abi.h` у Phase 5.1)
- **Версія ABI:** `EDMP_PROVIDER_ABI_VERSION = 1u`
- **Цільові компілятори:** MSVC 2022 x64 (C++20 / C99), GCC 12+ (Linux offline CI), `rustc` (`x86_64-pc-windows-msvc` / `x86_64-unknown-linux-gnu`)
- **Пов'язані документи:**
  - `docs/music_provider_architecture.md` — високорівнева архітектура провайдерів, `ProviderRegistry`, DSP та ImGui-оверлей
  - `include/edmp/ipc_protocol.h` — поточний бінарний layout `AudioRingHeader` (`192` байти)
  - `src/audio_ring_buffer.h` — реалізація `SpscAudioRingView`
  - `src/audio_source_plugin.h/.cpp` — RT-консюмер `EdmpSourcePlugin::Execute()`

---

## 1. Версіонування, бінарна сумісність і точки входу

### 1.1 Правила сумісності ABI

1. **Константа версії:** `EDMP_PROVIDER_ABI_VERSION = 1u`.
2. **Самоописові структури:** кожна публічна структура ABI починається з двох 32-бітних полів:
   ```c
   uint32_t struct_size;
   uint32_t abi_version;
   ```
   - Приймаюча сторона (і C++ хост, і Rust-провайдер) зобов'язана перевіряти:
     - `ptr != NULL`
     - `ptr->abi_version == EDMP_PROVIDER_ABI_VERSION`
     - `ptr->struct_size >= sizeof(ExpectedStruct)`
   - Якщо перевірка не пройдена — функція **ніколи** не розіменовує додаткові поля і повертає `EDMP_PROVIDER_ERR_INVALID_ARG` (або ігнорує колбек fail-open).
3. **Контракт out-структур (`get_info`):** перед викликом `get_info(EdmpProviderInfo* out_info)` C++ хост **зобов'язаний** обнулити `out_info` і заповнити `out_info->struct_size = sizeof(EdmpProviderInfo)` та `out_info->abi_version = EDMP_PROVIDER_ABI_VERSION`. Провайдер перевіряє `out_info != NULL`, `abi_version == EDMP_PROVIDER_ABI_VERSION`, `struct_size >= sizeof(EdmpProviderInfo)` перед записом (запобігаючи переповненню стеку старішого хоста при append-only розширенні).
4. **Append-only еволюція та `item_stride` для масивів:** у межах `abi_version == 1` дозволено лише додавати нові поля в кінець структур (із відповідним збільшенням `struct_size`). Для всіх суміжних масивів структур (`on_queue`, `on_search_results`, `on_browse_results`, `EdmpLyricsPayload::lines`) передається явний `uint32_t item_stride` / `line_stride`, а споживач зобов'язаний ітерувати елементи побайтово:
   ```c
   const EdmpQueueItem* item = (const EdmpQueueItem*)((const uint8_t*)items + (size_t)i * item_stride);
   ```
   і перевіряти `item_stride >= sizeof(ExpectedItem)` та `item->struct_size >= sizeof(ExpectedItem)`.
5. **Заборона мово-специфічних і платформо-залежних типів:** через межу FFI заборонено передавати `std::string`, `std::vector`, `std::optional`, Rust `String`, `Vec<T>`, `bool` або голі C `enum` (чиї базові типи різняться між MSVC `int` і GCC `unsigned int`). Усі коди помилок, стани й прапори передаються як фіксовані цілочисельні типи (`uint8_t`, `uint32_t`, `uint64_t`).

### 1.2 Єдина точка входу для кожного Rust-провайдера

Кожен провайдер компілюється як `staticlib` і експортує **одну** тривіально panic-free функцію з C-лінкуванням (повертає вказівник на `static` у `.rdata`, ніколи не алокує й не панікує):

```c
const EdmpProviderVTable* edmp_provider_ytm_get_vtable(void);      // Phase 5.2 (ytm-rs)
const EdmpProviderVTable* edmp_provider_spotify_get_vtable(void);  // Phase 6
const EdmpProviderVTable* edmp_provider_apple_get_vtable(void);    // Phase 6
```

- Повернутий `const EdmpProviderVTable*` дійсний протягом усього часу життя `EDMP.dll` (хост не викликає `free` на vtable).
- Якщо провайдер скомпільований із вимкненим feature-прапором (`EDMP_ENABLE_PROVIDER_*=OFF`), відповідний символ не лінкується і не реєструється у `ProviderRegistry`.

---

## 2. Точні C99/C++20 структури (`include/edmp/provider_abi.h`)

Нижченаведений заголовок синтаксично валідний для C99 (`gcc -std=c99 -Wall -Wextra -Wpedantic -Werror`) і C++20 (`g++ -std=c++20` / MSVC `/W4 /permissive-`):

```c
#ifndef EDMP_PROVIDER_ABI_H
#define EDMP_PROVIDER_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EDMP_PROVIDER_ABI_VERSION 1u

// Непрозорий хендл екземпляра провайдера (належить Rust-крейту)
typedef struct EdmpProviderHandle EdmpProviderHandle;

// Фіксовано-ширинний код результату всіх функцій C-ABI (у Rust: #[repr(transparent)] struct(u32))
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

// Бітова маска можливостей провайдера (64-bit, узгоджена з ProviderCapabilities)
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

// Фіксовані константи перелічень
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
#define EDMP_CMD_SEEK_MS           6u   // arg_u64 = position_ms
#define EDMP_CMD_SET_VOLUME        7u   // arg_f32 = [0.0..1.0] (лише для SupportsConnectDevice)
#define EDMP_CMD_SET_REPEAT        8u   // arg_u32_a = EDMP_REPEAT_*
#define EDMP_CMD_SET_SHUFFLE       9u   // arg_u32_a = 0 | 1
#define EDMP_CMD_SET_LIKE          10u  // arg_u32_a = EDMP_LIKE_*
#define EDMP_CMD_PLAY_QUEUE_INDEX  11u  // arg_u32_a = index
#define EDMP_CMD_REMOVE_QUEUE_ITEM 12u  // arg_u32_a = index
#define EDMP_CMD_MOVE_QUEUE_ITEM   13u  // arg_u32_a = from_index, arg_u32_b = to_index
#define EDMP_CMD_CLEAR_QUEUE       14u
#define EDMP_CMD_ENQUEUE_TRACK     15u  // str_arg_a = item_id, arg_u32_a = play_next (0|1)
#define EDMP_CMD_SEARCH            16u  // str_arg_a = query_utf8, arg_u32_a = EDMP_SEARCH_FILTER_*, request_generation
#define EDMP_CMD_BROWSE            17u  // arg_u32_a = EDMP_BROWSE_SECTION_*, str_arg_a = custom_section_id, str_arg_b = continuation_token, request_generation
#define EDMP_CMD_PLAY_CATALOG_ITEM 18u  // str_arg_a = item_id, arg_u32_a = EDMP_ITEM_*
#define EDMP_CMD_BEGIN_AUTH        19u  // arg_u32_a = EDMP_AUTH_METHOD_*
#define EDMP_CMD_CANCEL_AUTH       20u
#define EDMP_CMD_SUBMIT_TOKEN      21u  // str_arg_a = token_utf8 (НЕ логувати!)
#define EDMP_CMD_LOGOUT            22u
#define EDMP_CMD_APPLY_SETTING     23u  // str_arg_a = setting_key, str_arg_b = value_utf8

// Статичні метадані провайдера (усі const char* мають 'static lifetime)
typedef struct EdmpProviderInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* id;                 // "ytm", "spotify", "apple_music"
    const char* display_name;       // "YouTube Music", "Spotify", "Apple Music"
    const char* version;            // SemVer, напр. "0.1.0"
    EdmpProviderCapabilities capabilities_mask;
} EdmpProviderInfo;

// Конфігурація ініціалізації провайдера (передається хостом у create())
typedef struct EdmpProviderInitConfig {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* data_dir_utf8;      // "%APPDATA%\\EDMP\\providers\\<id>"
    const char* locale_utf8;        // напр. "uk-UA" або "en-US" (nullable)
    uint32_t is_wine_or_proton;     // 1 якщо виявлено wine_get_version, інакше 0
    uint32_t reserved;
} EdmpProviderInitConfig;

// Дескриптор спільного in-process SPSC аудіо-кільця (власник — C++ EdmpEngine)
typedef struct EdmpSpscRingDesc {
    uint32_t struct_size;
    uint32_t abi_version;
    void* header;                   // AudioRingHeader* (192 байти, alignas(64))
    float* samples;                 // capacity_frames * channels interleaved float32
    uint32_t capacity_frames;       // ступінь двійки (за замовч. 16384)
    uint32_t channels;              // строго 2 (interleaved stereo L, R)
    uint32_t initial_sample_rate;   // 48000 Hz
    uint32_t reserved;
} EdmpSpscRingDesc;

// Публічні метадані поточного треку (НІКОЛИ не містять токенів чи підписаних URL)
typedef struct EdmpTrackMetadata {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* track_id;           // UTF-8, nullable
    const char* title;              // UTF-8, nullable
    const char* artist;             // UTF-8, nullable
    const char* album;              // UTF-8, nullable
    const char* artwork_id;         // непрозорий ключ кешу, nullable
    uint64_t duration_ms;
    uint64_t generation;            // монотонно зростає при зміні треку
} EdmpTrackMetadata;

// Стан відтворення (40 байт, нуль неявного padding)
typedef struct EdmpPlaybackState {
    uint32_t struct_size;           // offset 0
    uint32_t abi_version;           // offset 4
    uint64_t position_ms;           // offset 8
    uint64_t duration_ms;           // offset 16
    uint8_t is_playing;             // offset 24 (0 | 1)
    uint8_t repeat_mode;            // offset 25 (EDMP_REPEAT_*)
    uint8_t shuffle;                // offset 26 (0 | 1)
    uint8_t like_status;            // offset 27 (EDMP_LIKE_*)
    float volume;                   // offset 28 ([0.0..1.0], ігнорується без SupportsConnectDevice)
    uint64_t generation;            // offset 32
} EdmpPlaybackState;

// Елемент черги відтворення
typedef struct EdmpQueueItem {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t index;
    uint32_t is_current;            // 0 | 1
    const char* item_id;            // UTF-8
    const char* title;              // UTF-8
    const char* artist;             // UTF-8
    const char* album;              // UTF-8, nullable
    uint64_t duration_ms;
} EdmpQueueItem;

// Елемент результату пошуку або навігації (Home / Library / Playlist)
typedef struct EdmpSearchItem {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t kind;                  // EDMP_ITEM_*
    uint32_t reserved;
    const char* item_id;            // UTF-8
    const char* title;              // UTF-8
    const char* subtitle;           // UTF-8 (виконавець / опис), nullable
    uint64_t duration_ms;
} EdmpSearchItem;

// Стан авторизації провайдера
typedef struct EdmpAuthState {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t status;                // EDMP_AUTH_*
    uint32_t expires_in_sec;        // для PendingDeviceCode / PendingLoopback
    const char* verification_uri;   // публічний URL для браузера (без секретів!), nullable
    const char* user_code;          // короткий код для введення користувачем, nullable
    const char* account_label;      // відображуване ім'я/email акаунта, nullable
    const char* error_message;      // людинозрозуміла помилка без токенів, nullable
} EdmpAuthState;

// Рядок тексту пісні (синхронізований або plain)
typedef struct EdmpLyricLine {
    uint32_t struct_size;
    uint32_t abi_version;
    uint64_t time_ms;               // 0 якщо unsynced
    const char* text_utf8;          // UTF-8
} EdmpLyricLine;

typedef struct EdmpLyricsPayload {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t is_synced;             // 0 | 1
    uint32_t line_count;
    uint32_t line_stride;           // sizeof(EdmpLyricLine) для безпечної побайтової ітерації
    uint32_t reserved;
    const EdmpLyricLine* lines;     // масив довжини line_count (borrowed на час колбеку)
    const char* source_attribution; // напр. "LRCLIB" / "Provider", nullable
    uint64_t generation;            // для відкидання застарілих текстів при зміні треку
} EdmpLyricsPayload;

typedef struct EdmpArtworkPayload {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t format;                // EDMP_ARTWORK_*
    uint32_t width;                 // >0 для RGBA8, опціонально для PNG/JPEG
    uint32_t height;
    uint32_t reserved;
    const uint8_t* data;            // borrowed на час колбеку
    size_t data_len;
    uint64_t generation;
} EdmpArtworkPayload;

// Дескриптор провайдер-специфічного налаштування (для capability-driven UI)
typedef struct EdmpSettingDesc {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t type;                  // EDMP_SETTING_*
    uint32_t requires_restart;      // 0 | 1
    const char* key;                // стабільний ключ, напр. "audio_quality"
    const char* label;              // UI-мітка
    const char* current_value_utf8; // серіалізоване значення ("true", "320", "high")
    float min_value;                // для INT/FLOAT
    float max_value;                // для INT/FLOAT
    uint32_t enum_count;            // для ENUM
    uint32_t reserved;
    const char* const* enum_labels; // масив довжини enum_count, nullable
} EdmpSettingDesc;

// Команда від C++ хоста до провайдера
typedef struct EdmpCommand {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t type;                  // EDMP_CMD_*
    uint32_t arg_u32_a;
    uint32_t arg_u32_b;
    uint32_t reserved;
    uint64_t arg_u64;
    uint64_t request_generation;    // повертається у on_search_results / on_browse_results
    float arg_f32;
    uint32_t pad0;
    const char* str_arg_a;          // borrowed UTF-8 на час виклику send_command, nullable
    const char* str_arg_b;          // borrowed UTF-8 на час виклику send_command, nullable
} EdmpCommand;

// Thread-safe колбеки від Rust-провайдера в C++ хост (НІКОЛИ не викликаються на Wwise RT thread).
// user_data вказує на безсмертний (process-lifetime) CallbackGate { atomic<bool> alive; ... }.
typedef struct EdmpHostCallbacks {
    uint32_t struct_size;
    uint32_t abi_version;
    void* user_data;

    // Повертає Unix epoch milliseconds у тому самому домені часу, що AudioEngineSharedState::current_time_ms.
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

// Таблиця віртуальних функцій провайдера
typedef struct EdmpProviderVTable {
    uint32_t struct_size;
    uint32_t abi_version;

    // Повертає статичну інформацію про провайдера (може викликатися до create()).
    // Хост ПЕРЕД викликом заповнює out_info->struct_size та out_info->abi_version.
    EdmpProviderResult (*get_info)(EdmpProviderInfo* out_info);

    // Створює екземпляр провайдера та запускає фоновий Tokio runtime (Non-RT).
    EdmpProviderResult (*create)(const EdmpProviderInitConfig* config,
                                 const EdmpHostCallbacks* callbacks,
                                 EdmpProviderHandle** out_handle);

    // Надає провайдеру ексклюзивне право писати PCM у спільне SPSC-кільце.
    EdmpProviderResult (*attach_ring)(EdmpProviderHandle* handle,
                                      const EdmpSpscRingDesc* ring);

    // Відкликає право запису в SPSC-кільце. Мусить дочекатися завершення поточного
    // Push-циклу (bounded wait <= 200 ms). При перевищенні повертає EDMP_PROVIDER_ERR_TIMEOUT;
    // у цьому разі хост зобов'язаний відправити старий буфер у карантин (НЕ перевикористовувати!).
    EdmpProviderResult (*detach_ring)(EdmpProviderHandle* handle);

    // Неблокуюча відправка команди (UI thread, < 1 ms: тільки enqueue у async-канал).
    EdmpProviderResult (*send_command)(EdmpProviderHandle* handle,
                                       const EdmpCommand* cmd);

    // Синхронно викликає visitor для кожного налаштування з локального кешу (< 1 ms).
    EdmpProviderResult (*enumerate_settings)(
        EdmpProviderHandle* handle,
        void (*visitor)(void* ctx, const EdmpSettingDesc* desc),
        void* ctx);

    // Знищує провайдера.
    // process_terminating == 0: чисте завершення (detach ring, shutdown Tokio <= 1500 ms, drop handle).
    // process_terminating != 0: DLL_PROCESS_DETACH fast-path (БЕЗ Box::from_raw, БЕЗ join(),
    //                           БЕЗ м'ютексів і дискового I/O — лише atomic stop flag через &*handle).
    EdmpProviderResult (*destroy)(EdmpProviderHandle* handle,
                                  uint32_t process_terminating);
} EdmpProviderVTable;

// Точки входу статичних Rust-провайдерів (тривіально panic-free, повертають 'static vtable)
const EdmpProviderVTable* edmp_provider_ytm_get_vtable(void);
const EdmpProviderVTable* edmp_provider_spotify_get_vtable(void);
const EdmpProviderVTable* edmp_provider_apple_get_vtable(void);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // EDMP_PROVIDER_ABI_H
```

---

## 3. Контракт запису PCM у SPSC-кільце та Memory Ordering

Провайдер працює безпосередньо з 192-байтним `AudioRingHeader` (`include/edmp/ipc_protocol.h`, майбутній `include/edmp/audio_ring_abi.h`), який читає `EdmpSourcePlugin::Execute()` (`src/audio_source_plugin.cpp`):

### 3.1 Бінарний layout `AudioRingHeader` (`#[repr(C, align(64))]`)

| Офсет (байти) | Поле | Тип у C++ / Rust | Власник запису | Memory Ordering (Rust Producer -> C++ Consumer) |
| :--- | :--- | :--- | :--- | :--- |
| `0` | `magic` | `uint32_t` (`0x504D4445` `"EDMP"`) | Хост (immutable) | Read-only після `InitializeHeader` |
| `4` | `version` | `uint32_t` (`1`) | Хост (immutable) | Read-only після `InitializeHeader` |
| `8` | `sample_rate` | `uint32_t` (`48000`) | Хост (immutable) | Read-only fallback rate |
| `12` | `channels` | `uint32_t` (`2`) | Хост (immutable) | Строго `2` (interleaved stereo) |
| `16` | `capacity_frames` | `uint32_t` (`16384`, power of 2) | Хост (immutable) | Read-only |
| `20` | `flags` | `AtomicU32` (`bit0=Active`, `bit1=Paused`) | Producer / Registry (**лише RMW `fetch_or`/`fetch_and`**) | `AcqRel`/`Release` при модифікації -> `Acquire` у `Execute()` |
| `24..63` | `reserved0`, `pad0[32]` | padding | — | — |
| `64` | `write_pos` | `AtomicU64` (монотонний лічильник фреймів) | **Лише Producer** | `Relaxed` load у producer; `Release` store **після** запису семплів -> `Acquire` load у `PopInterleaved()` |
| `72` | `producer_heartbeat_ms` | `AtomicU64` (Unix epoch ms) | **Лише Producer** | `Release` store -> `Acquire` load у `Execute()` |
| `80` | `stream_generation` | `AtomicU32` | Producer / Registry (після `detach_ring`) | `Release` при seek / track change / switch -> `Acquire` у `Execute()` (`GenReset`) |
| `84` | `producer_sample_rate` | `AtomicU32` (`8000..384000`) | **Лише Producer** | `Relaxed` (записується **до** `Release` на `write_pos`/`stream_generation`) |
| `88..127` | `pad1[40]` | padding | — | Ізоляція кеш-лінії producer |
| `128` | `read_pos` | `AtomicU64` | **Лише Consumer (RT)** | `Acquire` load у producer -> `Release` store у `PopInterleaved()` |
| `136` | `underrun_count` | `AtomicU64` | Consumer (RT) | `Relaxed` |
| `144` | `overrun_count` | `AtomicU64` | Producer | `Relaxed` |
| `152..191` | `pad2[40]` | padding | — | Загальний розмір: `192` байти (`3` cache lines) |

### 3.2 Обов'язкові правила для Rust Producer

1. **Домен часу `producer_heartbeat_ms`:** `src/dllmain.cpp` оновлює `AudioEngineSharedState::current_time_ms` функцією `EpochMs()` (**Unix epoch milliseconds**). Rust-провайдер отримує поточний час через `callbacks.now_epoch_ms(user_data)` (або `SystemTime::now().duration_since(UNIX_EPOCH)` в мс — ніколи `Instant::now()`), оновлюючи heartbeat щонайменше раз на `50–100 ms` під час активного відтворення (`disconnect_timeout_ms = 250 ms`).
2. **Атомарні модифікації `flags`:** оскільки `ProviderRegistry` може виставити `kAudioFlagPaused` перед `detach_ring()`, провайдер **зобов'язаний** змінювати `flags` виключно через `fetch_or` / `fetch_and` (ніколи сирим `store`, щоб не затерти `kAudioFlagPaused`). `SignalStreamReset()` скидає `flags.store(0, Release)` лише *після* завершення `detach_ring()`.
3. **Порядок операцій `PushInterleaved`:**
   - Завантажити `w = write_pos.load(Relaxed)` і `r = read_pos.load(Acquire)`.
   - Обчислити `free_frames = capacity_frames.saturating_sub((w.saturating_sub(r)) as u32)`.
   - Скопіювати `to_write = min(frame_count, free_frames)` фреймів у `samples` з wrap-around за маскою `capacity_frames - 1`.
   - **Після** завершення копіювання виконати `write_pos.store(w + to_write as u64, Release)` і `producer_heartbeat_ms.store(now_ms, Release)`.
   - Якщо `to_write < frame_count` — інкрементувати `overrun_count.fetch_add((frame_count - to_write) as u64, Relaxed)` (або виконати короткий backpressure sleep на decoder-потоці).
4. **Seek / зміна треку та `stream_generation`:**
   - Під час активного відтворення: при seek/зміні треку провайдер оновлює `producer_sample_rate` і інкрементує `stream_generation.fetch_add(1, Release)` **до** запису першого фрейму нового треку. У Phase 5.1 `PumpSharedTick` (`src/audio_source_plugin.cpp`) також синхронізує `cache.last_generation` під час `RingInactive`/`NoHeartbeat`, тому після `SignalStreamReset()` при перемиканні провайдерів початкові фрейми нового треку не відкидаються `FlushConsumer()`.
5. **Санітизація PCM:** провайдер пише скінченні семпли в `[-1.0, 1.0]` у повній шкалі (`0 dBFS`, без застосування master volume); `EdmpSourcePlugin::Execute()` додатково захищений `SanitizeSample()`.

---

## 4. Володіння пам'яттю, потокова модель та ізоляція панік

### 4.1 Правила володіння пам'яттю та lifetime `user_data`

- **Всі рядки в ABI — UTF-8 null-terminated `const char*`.**
- **Напрямок C++ -> Rust (`create`, `send_command`):** усі вказівники, передані хостом у параметрах, є **borrowed на час виклику функції**. Rust копіює потрібні рядки у власний `String` перед поверненням або передачею в інший потік.
- **Напрямок Rust -> C++ (`EdmpHostCallbacks::on_*`, `enumerate_settings` visitor):** усі вказівники на структури, масиви та `const char*` є **borrowed лише на час виконання колбеку**. C++ хост копіює дані у власні буфери під коротким м'ютексом і **ніколи** не зберігає сирі вказівники й не викликає `free()`/`delete` на пам'яті провайдера.
- **Виняток (`EdmpProviderInfo`):** рядки `id`, `display_name`, `version` мають `'static` lifetime (літерали у `.rdata`).
- **Обов'язковий безсмертний `CallbackGate` для `user_data` (захист від UAF):** C++ хост передає в `EdmpHostCallbacks::user_data` вказівник на об'єкт із process-lifetime (статичний слот `CallbackGate { std::atomic<bool> alive; CAbiProviderAdapter* adapter; }`), який **ніколи не звільняється** до завершення процесу. Перед `destroy(handle, 0)` або `destroy(handle, 1)` хост встановлює `gate->alive.store(false, release)`. Навіть якщо після таймауту `destroy(handle, 0)` від'єднаний Tokio-потік викличе колбек, він безпечно прочитає `alive == false` і негайно повернеться без Use-After-Free.
- **Жодного крос-алокаторного звільнення:** пам'ять, виділена в Rust (`Box::into_raw`), звільняється виключно в `destroy(handle, 0)` того самого Rust-крейту (`Box::from_raw`).

### 4.2 Потокова модель і жорсткий ліміт UI thread

| Функція VTable | Потік виклику | Вимога до затримки |
| :--- | :--- | :--- |
| `edmp_provider_*_get_vtable` | Будь-який Non-RT | `< 1 ms`, тривіально panic-free (`&'static`) |
| `get_info` | Будь-який Non-RT | `< 1 ms`, без алокацій і I/O |
| `create` | `ProviderRegistry::lifecycle_worker_` (ніколи `DllMain` / Wwise RT) | Допускає старт Tokio runtime та читання vault/settings |
| `attach_ring` / `detach_ring` | `ProviderRegistry::lifecycle_worker_` | `detach_ring`: bounded wait `<= 200 ms`, повертає `EDMP_PROVIDER_ERR_TIMEOUT` при зависанні |
| `send_command` | ImGui Render Thread або `RuntimeWorker` | **Строго `< 1 ms`, неблокуючий:** копіювання аргументів + `try_send()` у bounded Tokio `mpsc::Sender` (ємність `256`) |
| `enumerate_settings` | ImGui / `RuntimeWorker` | `< 1 ms`, читання локального кешу налаштувань (без мережі/диску) |
| `destroy(h, 0)` | `ProviderRegistry::lifecycle_worker_` / `EdpePlugin_Shutdown` | Чистий shutdown Tokio runtime (`<= 1500 ms`) + `Box::from_raw` + `drop` |
| `destroy(h, 1)` | `DllMain(DLL_PROCESS_DETACH)` під loader lock | **Строго non-blocking (`< 1 ms`):** лише `&*handle` atomic flags; **БЕЗ `Box::from_raw`**, без `join`, м'ютексів та I/O |

### 4.3 Обов'язковий шаблон Rust FFI-обгортки (ізоляція панік і loader lock safety)

Розкручування стеку Rust-паніки через `extern "C"` є **Undefined Behavior** і крашить `EliteDangerous64.exe`. Кожна `extern "C"` функція VTable зобов'язана обгортатися в `ffi_guard`:

```rust
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::time::Duration;

#[repr(transparent)]
#[derive(Copy, Clone, Eq, PartialEq, Debug)]
pub struct EdmpProviderResult(pub u32);

pub const EDMP_PROVIDER_OK: EdmpProviderResult = EdmpProviderResult(0);
pub const EDMP_PROVIDER_ERR_INVALID_ARG: EdmpProviderResult = EdmpProviderResult(1);
pub const EDMP_PROVIDER_ERR_PANICKED: EdmpProviderResult = EdmpProviderResult(7);

#[inline]
pub fn ffi_guard<F>(f: F) -> EdmpProviderResult
where
    F: FnOnce() -> EdmpProviderResult,
{
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(res) => res,
        Err(_) => EDMP_PROVIDER_ERR_PANICKED,
    }
}

pub unsafe extern "C" fn provider_destroy(
    handle: *mut EdmpProviderHandle,
    process_terminating: u32,
) -> EdmpProviderResult {
    ffi_guard(|| {
        if handle.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        if process_terminating != 0 {
            // DLL_PROCESS_DETACH (lpvReserved != nullptr) під Windows loader lock:
            // НІКОЛИ не створювати Box::from_raw (aliasing UB + ризик Drop під loader lock).
            // Працюємо виключно через shared &*handle над lock-free атоміками.
            let state = &*(handle as *const ProviderState);
            state.signal_atomic_stop_and_deactivate_ring();
            return EDMP_PROVIDER_OK;
        }
        // Чистий shutdown (process_terminating == 0): хост вже зупинив звернення до handle.
        let boxed = Box::from_raw(handle as *mut ProviderState);
        boxed.graceful_shutdown(Duration::from_millis(1500));
        drop(boxed);
        EDMP_PROVIDER_OK
    })
}
```

> **Обов'язково в `Cargo.toml`:** у профілі `release` для всіх `staticlib`-провайдерів мусить бути встановлено **`panic = "unwind"`** (заборонено `panic = "abort"`), інакше `catch_unwind` не спрацює і будь-яка паніка завершить процес `EliteDangerous64.exe`.

---

## 5. Інтеграція Rust `staticlib` у CMake та CI

### 5.1 Структура каталогу та CMake feature-прапори

```text
EDMP/
├── include/edmp/
│   ├── audio_ring_abi.h       # (Phase 5.3: перенесений AudioRingHeader із ipc_protocol.h)
│   └── provider_abi.h         # C-ABI v1 із розділу 2 цього документа
├── providers/                 # (Phase 5.2+: Rust workspace)
│   ├── Cargo.toml
│   ├── edmp-provider-abi/     # спільні #[repr(C)] типи + SPSC writer + ffi_guard
│   ├── edmp-dsp/              # спільний pre-ring DSP (EQ/limiter/ReplayGain)
│   ├── edmp-provider-ytm/     # crate-type = ["staticlib"], порт ytm-rs
│   ├── edmp-provider-spotify/ # (Phase 6, crate-type = ["staticlib"])
│   └── edmp-provider-apple/   # (Phase 6, crate-type = ["staticlib"])
└── CMakeLists.txt
```

Опції в `CMakeLists.txt` (усі за замовчуванням `OFF`, щоб офлайн C++ збірка та `ctest` працювали без Rust toolchain):

```cmake
option(EDMP_ENABLE_PROVIDER_YTM     "Build and link embedded YouTube Music (ytm-rs) Rust staticlib" OFF)
option(EDMP_ENABLE_PROVIDER_SPOTIFY "Build and link embedded Spotify Rust staticlib" OFF)
option(EDMP_ENABLE_PROVIDER_APPLE   "Build and link embedded Apple Music Rust staticlib" OFF)
```

Коли `EDMP_ENABLE_PROVIDER_YTM=ON`, CMake додає custom target, який викликає `cargo build --release --manifest-path providers/Cargo.toml -p edmp-provider-ytm --target <rust_target>`, лінкує отриманий `edmp_provider_ytm.lib` / `libedmp_provider_ytm.a` до `edmp_core` і виставляє `EDMP_HAS_PROVIDER_YTM=1`.

### 5.2 Вимоги до лінкування на Windows MSVC x64 та Linux CI

1. **Windows MSVC (`x86_64-pc-windows-msvc`):**
   - **Системні бібліотеки Windows** (уточнюються через `rustc --print=native-static-libs` для кожного крейту):
     ```cmake
     target_link_libraries(edmp_provider_ytm INTERFACE
         ws2_32 bcrypt userenv ntdll crypt32 advapi32 secur32 ole32 shell32
     )
     ```
   - **CRT паритет (`/MD`):** Rust `x86_64-pc-windows-msvc` за замовчуванням компілюється проти release DLL CRT (`/MD`). `EDMP.dll` у `Release` та `RelWithDebInfo` використовує `/MD` (плюс `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR` у `CMakeLists.txt` для Wine/Proton `MSVCP140.dll`). Збірки з увімкненими Rust-провайдерами виконуються в `Release` або `RelWithDebInfo` (або з `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL`), щоб уникнути конфлікту `/MDd` vs `/MD` (`LNK4098`).
   - **LTCG (`/GL` + `/LTCG`):** `EDMP_ENABLE_LTCG=ON` у `CMakeLists.txt` застосовується лише до C++ цілей (`EDMP`, `edmp_version_proxy`); Rust `staticlib` використовує власний `lto = "thin"` у `Cargo.toml`.
2. **Linux CI та GitHub Actions (`.github/workflows/CI.yml`):**
   - Базовий офлайн C++ прогін (`cmake -S . -B build -G Ninja -DEDMP_FETCH_MINHOOK=OFF -DEDMP_BUILD_TESTS=ON`, усі `EDMP_ENABLE_PROVIDER_*=OFF`) перевіряє C++ ядро, `ProviderRegistry` та C-ABI на C++ `MockProviderVTable` без Rust.
   - Windows CI job (`windows-latest` у `.github/workflows/CI.yml`) у Phase 5.2 додає встановлення `dtolnay/rust-toolchain` (`x86_64-pc-windows-msvc`), кешування `providers/target` і збірку з `-DEDMP_ENABLE_PROVIDER_YTM=ON`.

---

## 6. План верифікації та unit-тестів для C-ABI

1. **Compile-time ABI перевірки (`static_assert` у `tests/test_provider_abi.cpp` та Rust `#[test]`):**
   - `sizeof(AudioRingHeader) == 192` і точні `offsetof` для всіх полів (`magic=0`, `flags=20`, `write_pos=64`, `producer_heartbeat_ms=72`, `stream_generation=80`, `producer_sample_rate=84`, `read_pos=128`, `underrun_count=136`, `overrun_count=144`).
   - Перевірка, що `struct_size` (офсет `0`) та `abi_version` (офсет `4`) присутні в **кожній** публічній структурі `provider_abi.h` (включаючи `EdmpLyricLine`), та `sizeof(EdmpPlaybackState) == 40`.
   - Ідентичність бітів `EDMP_CAP_*` між C++ `ProviderCapabilities` і Rust `edmp-provider-abi`.
2. **C++ Mock-провайдер (`MockProviderVTable` у `tests/test_provider_abi.cpp`):**
   - Перевірка pre-fill валідації `get_info`, `nullptr`, заниженого `struct_size`, невірного `abi_version` (`0` або `99`) -> `EDMP_PROVIDER_ERR_INVALID_ARG`.
   - Перевірка `item_stride` при збільшеному розмірі елемента в `on_queue` / `on_search_results` / `on_browse_results` / `on_lyrics`.
   - Перевірка перемикання `MockA -> MockB`: `detach_ring(MockA)` строго до `attach_ring(MockB)`, очищення `kAudioFlagPaused`, збереження перших семплів нового треку у `EdmpSourcePlugin::Execute()`, та карантин буфера при `EDMP_PROVIDER_ERR_TIMEOUT`.
   - Перевірка `EDMP_PROVIDER_ERR_PANICKED`, `EDMP_PROVIDER_ERR_SHUTTING_DOWN`, immortal `CallbackGate` після `destroy(h, 0)` та lock-free `destroy(h, 1)`.
3. **Rust FFI-тести (`cargo test` у `edmp-provider-abi`, Phase 5.2):**
   - Навмисна `panic!("test")` усередині `ffi_guard` повертає `EDMP_PROVIDER_ERR_PANICKED`.
   - Інтеграційний тест SPSC: Rust producer записує `440 Hz` синусоїду у `AudioRingHeader + float[]`, C++ `SpscAudioRingView::PopInterleaved` читає біт-в-біт без underrun/overrun.
