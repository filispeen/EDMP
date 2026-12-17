# Архітектура мульти-провайдерного Music Core для EDMP

- **Статус:** Дизайн-специфікація (готова до реалізації Phase 5.1)
- **Базова ревізія кодової бази:** `EDMP` `main` (`cf77aa0` / `c6e8fc4`, C++20, MSVC 2022 x64 / GCC 12+, CMake + Ninja)
- **Цільова гра та рушій:** Elite Dangerous: Odyssey `4.5.0.0` (build `337337`), Audiokinetic Wwise `2019.2–2021.1` (`BKHD` v135, `48000 Hz`, `1024 samples/frame`), Windows x64 + Wine/Proton
- **Пов'язані документи:**
  - `docs/music_provider_abi.md` — точна специфікація версіонованого C-ABI v1 (`EDMP_PROVIDER_ABI_VERSION = 1`) для вбудованих Rust-провайдерів (`include/edmp/provider_abi.h`)
  - `docs/deep_audit_report.md` — аудит Phases 0–4, розділ 3 (попередній мінімальний контракт `IAudioSource`/`IMediaController`) та розділ 4 (Spatial Audio Phase A)
  - `PLAN.md` — дорожня карта EDMP (Phases 0–4, Spatial A–D, Phase 5–6)

---

## 1. Мета та архітектурні принципи

На етапі Phases 0–4 EDMP отримував PCM-аудіо та метадані через тимчасовий десктопний IPC-міст (`IpcAudioReceiver` через Windows Shared Memory `Local\EDMP_AudioRing_v1` та `IpcControlServer` через Named Pipe `\\.\pipe\EDMP_Control_v1` у `include/edmp/ipc_protocol.h`). Починаючи з **Phase 5**, EDMP переходить до вбудованого in-process аудіо-ядра на базі headless Rust-модуля **`ytm-rs`** (YouTube Music) із подальшим підключенням **Spotify** та **Apple Music** (Phase 6) без змін у Wwise RT-потоці (`EdmpSourcePlugin::Execute()`), рушії маршрутизації (`src/edmp_engine.h/.cpp`) або переписування оверлею (`src/imgui_overlay.cpp`).

### Непорушні інваріанти

1. **Повна RT-ізоляція аудіо-потоку Wwise:** `EdmpSourcePlugin::Execute()` читає **виключно** lock-free `SpscAudioRingView` (`src/audio_ring_buffer.h`) та атомарні поля `AudioEngineSharedState` (`src/audio_source_plugin.h`). Жоден провайдер не викликається, не блокується і не алокує пам'ять на аудіо-потоці Wwise.
2. **Один активний продюсер на SPSC-кільце:** `SpscAudioRingView` є строго Single-Producer / Single-Consumer. `ProviderRegistry` гарантує, що жодні два продюсери ніколи не мають одночасного доступу на запис до одного буфера кільця; при таймауті від'єднання старий буфер відправляється в карантин (ніколи не перевикористовується).
3. **Нуль крашів процесу гри від провайдерів:** кожен Rust-провайдер ізолює паніки через `std::panic::catch_unwind` на FFI-межі (`docs/music_provider_abi.md`, `panic = "unwind"`) і не допускає unwinding у C++ код `EliteDangerous64.exe`.
4. **Безпека `DllMain` / `DLL_PROCESS_DETACH`:** підтримуються обидва шляхи завершення (`process_terminating == false` — повний drain і зупинка runtime; `process_terminating == true` — строго lock-free non-blocking fast-path без `std::mutex`, `join()` і без `Box::from_raw` під Windows loader lock, узгоджено з `StopRuntimeInternal()` у `src/dllmain.cpp`).
5. **Нуль вбудованих WebView2/CEF усередині гри:** усі потоки авторизації виконуються поза процесом `EliteDangerous64.exe` (OAuth Device Code, зовнішній браузер через `ShellExecuteW`, локальний ephemeral loopback callback або ручний імпорт токена) без логування секретів.

---

## 2. Огляд рівнів і меж відповідальності

```mermaid
flowchart LR
    subgraph Providers["Провайдери (Non-RT, фонові потоки / Tokio runtime)"]
        YTM["ytm-rs staticlib (Phase 5.2)"]
        SPOT["Spotify staticlib (Phase 6)"]
        APPLE["Apple Music staticlib (Phase 6)"]
        IPC["IpcLegacyProvider (перехідний, Phase 5.1-5.2)"]
    end

    subgraph CppCore["C++ Music Core (Non-RT / UI Thread)"]
        ABI["CAbiProviderAdapter (include/edmp/provider_abi.h)"]
        REG["ProviderRegistry (1 активний producer + lifecycle_worker_)"]
        UI["ImGui Overlay (src/imgui_overlay.cpp, EdpeUiApi v2/v3)"]
        ENG["EdmpEngine (src/edmp_engine.h/.cpp)"]
    end

    subgraph SharedRing["Lock-Free Межа (Cache-line aligned)"]
        SRC["IAudioSource (InProcessAudioSource)"]
        RING["SpscAudioRingView (AudioRingHeader + float32 stereo)"]
        ATOM["AudioEngineSharedState (std::atomic)"]
    end

    subgraph WwiseRT["Wwise Audio Render Thread (Strict RT-Safe)"]
        PLUG["EdmpSourcePlugin::Execute() + RtBroadcastCache v2"]
        DSP["Vacuum LPF / COVAS Ducking / 5.1-7.1-9.1 Upmix"]
        WWISE["EliteDangerous64.exe Wwise 2019.2-2021.1 (BKHD v135)"]
    end

    YTM --> ABI
    SPOT --> ABI
    APPLE --> ABI
    ABI --> REG
    IPC --> REG

    UI <-->|"non-blocking commands / generation-gated snapshots"| REG
    UI <-->|"Wwise / Spatial / Hijack controls"| ENG
    REG -->|"SetVolume / Telemetry / Ring swap"| ENG

    REG -->|"active producer writes float32 PCM"| SRC
    SRC --> RING
    ENG -->|"ring_header / ring_samples / gains / DSP targets"| ATOM

    RING -->|"PopInterleaved (acquire/release)"| PLUG
    ATOM -->|"relaxed/acquire loads"| PLUG
    PLUG --> DSP
    DSP --> WWISE
```

### Розподіл відповідальності за потоками

| Потік | Компоненти | Дозволені операції | Заборонено |
| :--- | :--- | :--- | :--- |
| **Wwise RT Thread** | `EdmpSourcePlugin::Execute()`, `RtBroadcastCache`, `LinearStereoResampler`, `SpscAudioRingView::PopInterleaved()` | Lock-free атоміки, копіювання PCM, детермінований DSP | Heap-алокації, м'ютекси, I/O, логування, Win32 syscalls, виклики провайдерів |
| **ImGui Render Thread** (`EdpePlugin_OnImGuiTabEx`) | `RenderEdmpUi()` (`src/imgui_overlay.cpp`) | Читання `thread_local` generation-gated снапшотів, неблокуючі команди (`< 1 ms`) у `ProviderRegistry` | Синхронні мережеві/дискові виклики, очікування Tokio, per-frame heap-алокації |
| **EDMP RuntimeWorker Thread** (`src/dllmain.cpp`) | `RuntimeWorker()`, `EdmpEngine` polling, `Status.json`/Journal, heartbeat clock `UpdateClockTick()`, debounced `SaveConfig()`, standalone hotkeys `F8`/`F9`/`F10` | Періодичний polling (`25 ms`), оновлення `current_time_ms` (Unix epoch ms), маршрутизація Wwise | Блокування на ініціалізації/перемиканні провайдерів, що затримує `current_time_ms` понад `disconnect_timeout_ms` (`250 ms`) |
| **ProviderRegistry Lifecycle Thread** (`lifecycle_worker_`) | `ProviderRegistry::InitializeAll()`, `SwitchProvider()`, `ShutdownAll(false)` | Створення/зупинка провайдерів, `attach_ring`/`detach_ring` (bounded wait `<= 200 ms`), карантин і підміна буфера кільця | Виклики ImGui API або Wwise RT-функцій |
| **Provider Worker / Tokio Runtime** (усередині Rust `staticlib`) | Мережеві API, автентифікація, декодування (Opus/AAC/Vorbis/FLAC), `edmp-dsp` pre-ring DSP, запис PCM у SPSC | Асинхронний HTTP/TLS, дисковий кеш/vault, push PCM у `SpscAudioRingView`, виклик thread-safe `EdmpHostCallbacks` | Виклики Wwise API, ImGui API, або unwinding через `extern "C"` |

---

## 3. Провайдер-незалежна C++ модель

Цей розділ розширює мінімальний начерк `IAudioSource` / `IMediaController` із `docs/deep_audit_report.md` (розділ 3) до повної мульти-провайдерної моделі. Точні бінарні C-структури для Rust-адаптера визначено в `docs/music_provider_abi.md` (`include/edmp/provider_abi.h`).

### 3.1 `IAudioSource` та `InProcessAudioSource`

`EdmpSourcePlugin::Execute()` вже читає аудіо через атомарні поля в `AudioEngineSharedState` (`src/audio_source_plugin.h`):
- `std::atomic<ipc::AudioRingHeader*> ring_header`
- `std::atomic<float*> ring_samples`
- `std::atomic<std::uint32_t> active_ring_readers` (lock-free лічильник активних RT-читачів для безпечного drain у `EdmpEngine::Shutdown()`).

Щоб перемикання провайдерів (`YTM <-> Spotify <-> Apple Music`) у штатному сценарії **не потребувало** зупинки чи перезапуску Wwise-голосів (`StartBusVoiceLocked` / `StartSpatialCockpitVoicesLocked` / `HijackManager`), у **Phase 5.1** вводиться **`InProcessAudioSource`** (обгортка над `OwnedSpscAudioRing` із `src/audio_ring_buffer.h`, вирівняним по 64 байти, `capacity_frames = 16384` — `~341 ms @ 48 kHz`; у Phase 5.1 `OwnedSpscAudioRing` отримує `View() const noexcept` та `= delete` на копіювання/присвоєння).

```cpp
namespace edmp {

class IAudioSource {
public:
    virtual ~IAudioSource() = default;

    // Ініціалізує буфер SPSC-кільця (in-process heap або legacy SHM). Non-RT thread only.
    virtual bool Open(std::uint32_t default_sample_rate, std::uint32_t capacity_frames) = 0;

    // Звільняє ресурси кільця. Викликається ЛИШЕ після drain active_ring_readers.
    virtual void Close() noexcept = 0;

    [[nodiscard]] virtual bool IsOpen() const noexcept = 0;
    [[nodiscard]] virtual SpscAudioRingView View() const noexcept = 0;

    // Викликається ПІСЛЯ зупинки продюсера (detach_ring):
    // 1) очищує flags = 0 (знімає І kAudioFlagActive, І kAudioFlagPaused);
    // 2) обнуляє producer_heartbeat_ms = 0;
    // 3) інкрементує stream_generation (release).
    virtual void SignalStreamReset() noexcept = 0;

    // RT-safe перевірка живості продюсера (лише atomic loads).
    [[nodiscard]] virtual bool IsProducerAlive(std::uint64_t now_ms,
                                               std::uint32_t timeout_ms) const noexcept = 0;
};

}  // namespace edmp
```

- **Phase 5.1:** `InProcessAudioSource` реалізується разом із `ProviderRegistry` і тестується на C++ `MockProviderVTable`; існуючий `IpcAudioReceiver` (`src/ipc_audio_receiver.h`) тимчасово адаптується під `IAudioSource` для перехідного `IpcLegacyProvider`.
- **Phase 5.2+:** `EdmpEngine` за замовчуванням працює з `InProcessAudioSource`, вказівники `(AudioRingHeader*, float*)` якого передаються активному Rust-провайдеру через `EdmpSpscRingDesc` (`docs/music_provider_abi.md`).
- **Phase 5.3:** після видалення десктопного IPC структура `AudioRingHeader` (`192` байти, cache-line separated) та константи `kAudioRingMagic`, `kAudioRingVersion`, `kAudioFlagActive`, `kAudioFlagPaused` переносяться з `include/edmp/ipc_protocol.h` до `include/edmp/audio_ring_abi.h` (без зміни бінарного layout), а `ipc_protocol.h`, `IpcAudioReceiver` та `IpcControlServer` видаляються.

### 3.2 `ProviderCapabilities` bitmask

Кожен провайдер статично декларує можливості через 64-бітну маску `ProviderCapabilities` (біт-в-біт ідентичну до `EDMP_CAP_*` у `docs/music_provider_abi.md`):

| Біт | Символ C++ (`ProviderCapabilities`) | Константа C-ABI | Призначення |
| :--- | :--- | :--- | :--- |
| `1ULL << 0` | `SupportsSeek` | `EDMP_CAP_SUPPORTS_SEEK` | Перемотування поточної композиції (`SeekMs`) |
| `1ULL << 1` | `SupportsQueueEdit` | `EDMP_CAP_SUPPORTS_QUEUE_EDIT` | Перегляд та редагування черги |
| `1ULL << 2` | `SupportsSearch` | `EDMP_CAP_SUPPORTS_SEARCH` | Текстовий пошук треків / альбомів / плейлистів / виконавців |
| `1ULL << 3` | `SupportsLibrary` | `EDMP_CAP_SUPPORTS_LIBRARY` | Перегляд бібліотеки, Home-секцій, плейлистів, збережених треків |
| `1ULL << 4` | `SupportsLyrics` | `EDMP_CAP_SUPPORTS_LYRICS` | Отримання синхронізованих або текстових слів пісні |
| `1ULL << 5` | `SupportsArtwork` | `EDMP_CAP_SUPPORTS_ARTWORK` | Завантаження байтів обкладинки треку (PNG/JPEG/RGBA8) |
| `1ULL << 6` | `SupportsLikes` | `EDMP_CAP_SUPPORTS_LIKES` | Дії Like / Dislike / Remove Rating для поточного треку |
| `1ULL << 7` | `SupportsSponsorBlock` | `EDMP_CAP_SUPPORTS_SPONSORBLOCK` | Пропуск не-музичних сегментів (інтро/аутро/спонсор) — YTM |
| `1ULL << 8` | `SupportsEq` | `EDMP_CAP_SUPPORTS_EQ` | Вбудований у pre-ring параметричний еквалайзер |
| `1ULL << 9` | `SupportsOfflineCache` | `EDMP_CAP_SUPPORTS_OFFLINE_CACHE` | Локальний дисковий кеш аудіопотоків |
| `1ULL << 10` | `SupportsConnectDevice` | `EDMP_CAP_SUPPORTS_CONNECT_DEVICE` | Режим керованого пристрою (напр., Spotify Connect `[NEEDS REPO VERIFICATION]`) |

### 3.3 `IMediaProvider` та C++ структури снапшотів

Усі методи `Copy*Snapshot(..., std::uint64_t& in_out_generation)` є **generation-gated**: якщо внутрішня `generation` провайдера дорівнює `in_out_generation`, метод миттєво повертає `false` без копіювання векторів/рядків і без heap-алокацій на потоці ImGui (60–144 FPS).

```cpp
namespace edmp {

enum class RepeatMode : std::uint8_t { Off = 0, All = 1, One = 2 };
enum class LikeStatus : std::uint8_t { None = 0, Liked = 1, Disliked = 2 };
enum class AuthStatus : std::uint8_t {
    Unauthenticated = 0, PendingDeviceCode = 1, PendingLoopback = 2,
    PendingTokenInput = 3, Authenticated = 4, Expired = 5, Error = 6
};
enum class AuthMethod : std::uint32_t { Auto = 0, DeviceCode = 1, Loopback = 2, ManualToken = 3 };
enum class SearchFilter : std::uint32_t { All = 0, Tracks = 1, Albums = 2, Artists = 3, Playlists = 4 };
enum class BrowseSection : std::uint32_t { Home = 0, Library = 1, Playlists = 2, Liked = 3, Custom = 4 };
enum class CatalogItemKind : std::uint32_t { Track = 0, Album = 1, Artist = 2, Playlist = 3, Section = 4 };
enum class ArtworkFormat : std::uint32_t { None = 0, Png = 1, Jpeg = 2, Rgba8 = 3 };
enum class SettingType : std::uint32_t { Bool = 0, Int = 1, Float = 2, Enum = 3, String = 4 };

struct ProviderInitConfig {
    std::string data_dir_utf8;
    std::string locale_utf8;
    bool is_wine_or_proton = false;
};

struct PlaybackStateSnapshot {
    std::uint64_t position_ms = 0;
    std::uint64_t duration_ms = 0;
    bool is_playing = false;
    RepeatMode repeat_mode = RepeatMode::Off;
    bool shuffle = false;
    LikeStatus like_status = LikeStatus::None;
    float volume = 1.0f;
    std::uint64_t generation = 0;
};

struct TrackMetadataSnapshot {
    std::string track_id;
    std::string title;
    std::string artist;
    std::string album;
    std::string artwork_id;
    std::uint64_t duration_ms = 0;
    std::uint64_t generation = 0;
};

struct AuthStateSnapshot {
    AuthStatus status = AuthStatus::Unauthenticated;
    std::uint32_t expires_in_sec = 0;
    std::string verification_uri;
    std::string user_code;
    std::string account_label;
    std::string error_message;
    std::uint64_t generation = 0;
};

struct QueueItemEntry {
    std::uint32_t index = 0;
    bool is_current = false;
    std::string item_id;
    std::string title;
    std::string artist;
    std::string album;
    std::uint64_t duration_ms = 0;
};

struct QueueSnapshot {
    std::vector<QueueItemEntry> items;
    std::uint64_t generation = 0;
};

struct CatalogItemEntry {
    CatalogItemKind kind = CatalogItemKind::Track;
    std::string item_id;
    std::string title;
    std::string subtitle;
    std::uint64_t duration_ms = 0;
};

struct CatalogListSnapshot {
    std::vector<CatalogItemEntry> items;
    std::string continuation_token;
    std::uint64_t request_generation = 0;
    std::uint64_t generation = 0;
};

struct LyricLineEntry {
    std::uint64_t time_ms = 0;
    std::string text_utf8;
};

struct LyricsSnapshot {
    bool is_synced = false;
    std::vector<LyricLineEntry> lines;
    std::string source_attribution;
    std::uint64_t generation = 0;
};

struct ArtworkSnapshot {
    ArtworkFormat format = ArtworkFormat::None;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> bytes;
    std::uint64_t generation = 0;
};

struct ProviderSettingDesc {
    SettingType type = SettingType::Bool;
    bool requires_restart = false;
    std::string key;
    std::string label;
    std::string current_value_utf8;
    float min_value = 0.0f;
    float max_value = 1.0f;
    std::vector<std::string> enum_labels;
};

class IMediaProvider {
public:
    virtual ~IMediaProvider() = default;

    [[nodiscard]] virtual std::string_view ProviderId() const noexcept = 0;
    [[nodiscard]] virtual std::string_view DisplayName() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t Capabilities() const noexcept = 0;
    [[nodiscard]] virtual bool IsConnected() const noexcept = 0;

    // Lifecycle (викликається лише з ProviderRegistry::lifecycle_worker_ або ShutdownAll)
    virtual bool Initialize(const ProviderInitConfig& cfg) = 0;
    virtual std::uint32_t AttachAudioRing(const EdmpSpscRingDesc& ring) = 0;
    virtual std::uint32_t DetachAudioRing() = 0;
    virtual void Shutdown(bool process_terminating) noexcept = 0;

    // Неблокуючі команди (UI / RuntimeWorker, < 1 ms)
    virtual bool SendCommand(const EdmpCommand& cmd) noexcept = 0;

    // Generation-gated снапшоти (повертають false без копіювання, якщо generation не змінилась)
    virtual bool CopyPlaybackState(PlaybackStateSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyMetadata(TrackMetadataSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyAuthState(AuthStateSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyQueue(QueueSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopySearchResults(CatalogListSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyBrowseResults(CatalogListSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyLyrics(LyricsSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyArtwork(ArtworkSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopySettingsSchema(std::vector<ProviderSettingDesc>& out,
                                    std::uint64_t& in_out_gen) const = 0;
};

}  // namespace edmp
```

### 3.4 `ProviderRegistry`, карантин кільця та протокол перемикання

`ProviderRegistry` володіє фіксованою lock-free таблицею слотів, що гарантує безпечний обхід під Windows loader lock:

```cpp
static constexpr std::size_t kMaxProviders = 8u;
std::array<std::atomic<IMediaProvider*>, kMaxProviders> slots_{};
std::atomic<std::size_t> active_slot_index_{kMaxProviders};
```

- Таблиця `slots_` заповнюється один раз на старті в `InitializeAll()` до запуску провайдерів і **ніколи не реалокується**.
- Усі довгі операції (`InitializeAll()`, `SwitchProvider()`, `ShutdownAll(false)`) виконуються на виділеному non-RT потоці **`ProviderRegistry::lifecycle_worker_`**, тому `RuntimeWorker` (`src/dllmain.cpp`) **ніколи** не блокується і продовжує стабільно оновлювати `UpdateClockTick(EpochMs())` кожні `25 ms` (запас `10x` до `disconnect_timeout_ms = 250 ms`).

#### Протокол перемикання `SwitchProvider(new_id)` (на `lifecycle_worker_`)

1. UI викликає неблокуючий `RequestSwitchProvider(new_id)` -> запис у `pending_switch_id_` + `notify_one()` на `lifecycle_worker_`.
2. **Fade-out і зупинка старого провайдера:**
   - `ProviderRegistry` виставляє біт паузи через атомарний RMW: `header->flags.fetch_or(kAudioFlagPaused, std::memory_order_release)`.
   - `EdmpSourcePlugin::Execute()` на наступному Wwise-тіку (`~21.3 ms @ 1024 frames / 48 kHz`) бачить `AudioRenderState::RingPaused` і виконує лінійний fade-out за `256` семплів (`~5.3 ms`).
   - `ProviderRegistry` викликає `old_provider->DetachAudioRing()` (bounded wait `<= 200 ms`).
3. **Обробка результату `DetachAudioRing()` (захист SPSC-інваріанта від UB/UAF):**
   - **Штатно (`EDMP_PROVIDER_OK`):** старий producer гарантовано зупинений. `ProviderRegistry` викликає `audio_source_->SignalStreamReset()`:
     - `header->flags.store(0u, std::memory_order_release)` — знімає **обидва** біти (`kAudioFlagActive` і `kAudioFlagPaused`, виключаючи «залипання» паузи);
     - `header->producer_heartbeat_ms.store(0u, std::memory_order_release)`;
     - `header->stream_generation.fetch_add(1u, std::memory_order_release)`.
   - **Аварійно (`EDMP_PROVIDER_ERR_TIMEOUT`):** старий потік продюсера завис і досі може тримати raw-вказівники на старе кільце. `ProviderRegistry` **ЗАБОРОНЕНО** підключати нового провайдера до того самого буфера! Натомість старий `InProcessAudioSource` поміщається в **карантин** (`quarantined_rings_` — не звільняється до завершення процесу), створюється новий `InProcessAudioSource`, `EdmpEngine::SwapAudioRing()` атомарно оновлює `ring_header`/`ring_samples` після drain `active_ring_readers` (50 ms), і новий провайдер отримує новий буфер.
4. **Запобігання втраті початкових семплів при `GenReset`:**
   - У поточному `src/audio_source_plugin.cpp:498–529` перевірки `RingInactive`/`RingPaused`/`NoHeartbeat` повертаються *до* перевірки `stream_generation`, через що перший активний тік нового провайдера спричиняє `FlushConsumer()` і відкидає вже записані перші фрейми.
   - У **Phase 5.1** у `PumpSharedTick` (`src/audio_source_plugin.cpp`) додається синхронізація при неактивному стані (`RingInactive`/`NoHeartbeat`): якщо `gen != cache.last_generation`, RT-потік оновлює `cache.last_generation = gen`, викликає `cache.resampler.Reset()` і `ring.FlushConsumer()` ще *поки кільце неактивне*. Коли новий провайдер згодом записує `producer_sample_rate`, пушить перші фрейми і піднімає `kAudioFlagActive` через `fetch_or`, `Execute()` одразу відтворює початок треку без втрати семплів і без перезапуску Wwise-голосів.
5. **Активація нового провайдера:**
   - `new_provider->AttachAudioRing(ring_desc)` передає вказівники на активне `InProcessAudioSource`.
   - `active_slot_index_.store(new_idx, std::memory_order_release)`, `edmp.ini` позначається `dirty` (debounced save `750 ms`).

#### Домен часу `producer_heartbeat_ms`

`RuntimeWorker` (`src/dllmain.cpp:55–59, 293–294`) записує в `AudioEngineSharedState::current_time_ms` значення `EpochMs()` (**Unix epoch milliseconds**, `std::chrono::system_clock::now()`). Щоб унеможливити розбіжність доменів часу (наприклад, `Instant` vs `SystemTime`), `EdmpHostCallbacks` (`docs/music_provider_abi.md`) надає функцію `now_epoch_ms()`, яка повертає той самий `EpochMs()` хоста; Rust-провайдер зобов'язаний використовувати її (або еквівалентний `UNIX_EPOCH` ms) при оновленні `producer_heartbeat_ms`.

### 3.5 Життєвий цикл у процесі гри (`DllMain` / `DLL_PROCESS_DETACH`)

Інтеграція з `src/dllmain.cpp` строго наслідує двошляховий механізм `StopRuntimeInternal(bool process_terminating)`:

1. **Запуск (`StartRuntimeInternal` -> `RuntimeWorker`):**
   - `DllMain(DLL_PROCESS_ATTACH)` ніколи не ініціалізує Rust-провайдерів і не запускає Tokio runtime (заборонено під Windows loader lock).
   - Після `EdmpEngine::Initialize()` (`InProcessAudioSource` відкрито та прив'язано до `AudioEngineSharedState`), `RuntimeWorker` запускає `g_provider_registry.StartAsync(...)`, який на своєму потоці `lifecycle_worker_` ініціалізує зареєстровані провайдери й активує збережений у `edmp.ini` провайдер (`"ytm"`, або `"ipc_legacy"` у Phase 5.1).
   - Standalone-хоткеї `F8`/`F9`/`F10` (`src/dllmain.cpp:451–469`) та legacy-точка входу `EdpePlugin_OnImGuiTab()` (`RenderEdmpImGuiTab`) переводяться з `g_control_server` на `g_provider_registry.ActiveProvider()->SendCommand(...)`.

2. **Шлях A — Чисте вивантаження (`process_terminating == false`: `EdpePlugin_Shutdown()` або `FreeLibrary` з `lpvReserved == nullptr`):**
   - `g_stop_requested = true`, `g_worker_thread.join()`.
   - Збереження `pending_cfg` (`edmp.ini`).
   - `g_provider_registry.ShutdownAll(/*process_terminating=*/false)`:
     - зупиняє `lifecycle_worker_`, викликає `DetachAudioRing()` та `Shutdown(false)` для активного й решти провайдерів (bounded shutdown Tokio `<= 1500 ms`);
     - якщо будь-який провайдер перевищив таймаут — відповідне `InProcessAudioSource` переводиться в карантин (intentional leak замість Use-After-Free).
   - `g_engine.Shutdown()` (точний порядок у `src/edmp_engine.cpp:2416–2462`): спершу зупиняє Wwise-голоси, вивантажує банки та розреєстровує `GameObj`, а **потім** обнуляє `ring_header`/`ring_samples`, виконує 50 ms drain `active_ring_readers` і закриває `InProcessAudioSource` (якщо воно не в карантині).
   - `WwiseRecon::Uninstall()`.

3. **Шлях B — Завершення процесу гри (`process_terminating == true`: `DLL_PROCESS_DETACH` з `lpvReserved != nullptr`):**
   - Windows утримує loader lock; інші потоки вже могли бути примусово завершені ОС.
   - `g_stop_requested = true`, `g_host_log_fn = nullptr`, `g_worker_thread.detach()`.
   - `g_provider_registry.ShutdownAll(/*process_terminating=*/true)`:
     - **нуль `std::mutex`**, **нуль `join()`** (`lifecycle_worker_.detach()`): lock-free обхід `slots_` через `atomic::load(acquire)` і виклик `destroy(handle, /*process_terminating=*/1)`;
     - на стороні Rust fast-path **не викликає** `Box::from_raw`, `Runtime::shutdown_timeout`, `JoinHandle::join`, `Mutex::lock` чи дисковий I/O — лише через `&*handle` виставляє атомарний стоп-прапор і знімає `kAudioFlagActive` (`fetch_and`).
   - Жодних викликів `EdmpEngine::Shutdown()`, MinHook або Wwise API.

---

## 4. Матриця провайдерів (YouTube Music / Spotify / Apple Music)

| Критерій | YouTube Music (Phase 5.2) | Spotify (Phase 6) | Apple Music (Phase 6) |
| :--- | :--- | :--- | :--- |
| **Базовий Rust-проєкт** | **`ytm-rs`** (існуюче headless-ядро проєкту, порт у `staticlib`) | Open-source Rust-екосистема сімейства `librespot` (`librespot-core`, `librespot-playback`, `librespot-metadata`) `[NEEDS REPO VERIFICATION]` | Open-source Rust-клієнти Apple Music API / MusicKit `[NEEDS REPO VERIFICATION]` |
| **Авторизація (без WebView)** | OAuth 2.0 Device Code Flow (TV/Limited-Input client) + `ShellExecuteW`/copy URL; альтернативно імпорт browser auth/cookies у зашифрований vault | OAuth 2.0 PKCE через зовнішній браузер + локальний loopback (`127.0.0.1:0`) або Zeroconf/Spotify Connect discovery `[NEEDS REPO VERIFICATION]` | Developer Token + Music-User-Token через зовнішній браузер / локальний callback або ручний імпорт токена у vault `[NEEDS REPO VERIFICATION]` |
| **Потік і декодування** | HLS / DASH / progressive (`Opus` 48 kHz, `AAC/M4A` 44.1 kHz) -> декодер `symphonia`/Opus -> `float32 interleaved stereo` + `producer_sample_rate` | Ogg Vorbis (44.1 kHz) / lossless (якщо підтримується крейтом) через `librespot-audio` / `symphonia` -> `float32 interleaved stereo` `[NEEDS REPO VERIFICATION]` | HLS AAC / ALAC -> `symphonia` / декодер -> `float32 interleaved stereo` `[NEEDS REPO VERIFICATION]` |
| **Типові обмеження / DRM** | Термін дії stream URL, InnerTube rate limits, анти-бот перевірки (PO token); YouTube Music Premium покращує якість/усуває рекламу | Потрібна підписка **Spotify Premium** для прямого аудіопотоку через `librespot`; протокольні зміни з боку Spotify `[NEEDS REPO VERIFICATION]` | **Критичне обмеження FairPlay DRM:** повні треки Apple Music захищені FairPlay; без відкритого легального декриптора в Rust-крейті доступні лише 30-с preview або потоки без DRM, якщо обраний крейт не має сумісного рішення `[NEEDS REPO VERIFICATION]` |
| **Очікувані `ProviderCapabilities`** | `Seek`, `QueueEdit`, `Search`, `Library`, `Lyrics`, `Artwork`, `Likes`, `SponsorBlock`, `Eq`, `OfflineCache` | `Seek`, `QueueEdit`, `Search`, `Library`, `Artwork`, `Likes`, `ConnectDevice` (`Lyrics`/`OfflineCache` — залежно від крейту `[NEEDS REPO VERIFICATION]`) | `Seek`, `QueueEdit`, `Search`, `Library`, `Artwork`, `Likes`, `Lyrics` (у межах доступного API `[NEEDS REPO VERIFICATION]`) |
| **Цільовий crate / ABI entry** | `edmp-provider-ytm` -> `edmp_provider_ytm_get_vtable()` | `edmp-provider-spotify` -> `edmp_provider_spotify_get_vtable()` | `edmp-provider-apple` -> `edmp_provider_apple_get_vtable()` |

---

## 5. Розподіл DSP та модель гучності

### 5.1 Чотири рівні обробки аудіо

| Рівень | Де виконується | Функції | Провайдер-залежність |
| :--- | :--- | :--- | :--- |
| **1. Провайдер-специфічний шар** | Rust decoder thread (усередині провайдера) | Декодування кодека -> `float32 stereo`, SponsorBlock skip (`SupportsSponsorBlock`), читання нативних тегів гучності (`loudnessDb` у YTM; ReplayGain у Spotify `[NEEDS REPO VERIFICATION]`; Sound Check у Apple Music `[NEEDS REPO VERIFICATION]`) | Специфічний для провайдера |
| **2. Спільний pre-ring DSP-шар** | Rust crate **`edmp-dsp`** (викликається на non-RT decoder thread перед записом у SPSC) | Нормалізація гучності (ReplayGain / EBU R128), параметричний EQ (`SupportsEq`), brickwall peak limiter (`-0.3 dBFS`), stereo width / spectrum FFT для UI | Спільний для всіх Rust-провайдерів |
| **3. Wwise RT-шар EDMP** | `EdmpSourcePlugin::Execute()` (`src/audio_source_plugin.cpp`, **Wwise RT thread**) | `LinearStereoResampler` (`src_rate -> 48000 Hz`), `SanitizeSample` (`NaN`/`Inf`/denormals/кліпінг), `PerceptualVolumeToGain(v^3)`, canopy-breach vacuum 2-pole LPF, COVAS ducking, `RtBroadcastCache` v2 (5.1/7.1/9.1 surround upmix + Haas delay `8192`) | **Повністю провайдер-незалежний** |
| **4. Wwise Non-RT Spatial & Routing** | `EdmpEngine` + `WwiseRecon` (`src/edmp_engine.cpp`, `src/cockpit_spatial.cpp`, `src/hijack_manager.cpp`, **`RuntimeWorker`**) | 3D `CockpitStereoLR` / 5.1 / 7.1 / 9.1 позиціонування та `ShipFrame` anchoring, `AutoEnvReverb` (AuxBus mirroring), `HijackManager` (`0xa64a30a2`, `SuitHelmet` crossfade), `Status.json` context transitions | **Повністю провайдер-незалежний** |

### 5.2 Єдина модель гучності без подвійного послаблення

- У режимі `IpcLegacyProvider` (Phase 4 / перехідний 5.1) зберігається поточна поведінка `AudioEngineSharedState::ipc_volume_controlled = true`: зовнішній `ytm-rs` масштабує PCM pre-tap, а `EdmpSourcePlugin::Execute()` використовує `pcm_gain = 1.0f`.
- Для **всіх вбудованих Rust-провайдерів** (Phase 5.2+) `ipc_volume_controlled = false`:
  - Провайдер **завжди** пише в SPSC-кільце PCM у повній шкалі (`0 dBFS`, після нормалізації/EQ/limiter в `edmp-dsp`), **не застосовуючи** master volume.
  - Єдиним місцем масштабування Master Volume є `EdmpSourcePlugin::Execute()` (`PerceptualVolumeToGain(v^3)`), а поканальне мікшування виконується через `bus_target_gain[8]`.
  - Команда `EDMP_CMD_SET_VOLUME` передається провайдеру лише якщо він декларує `SupportsConnectDevice` (для синхронізації позиції повзунка на віддаленому контролері `[NEEDS REPO VERIFICATION]`).

---

## 6. Capability-Driven ImGui Overlay

Поточний оверлей (`src/imgui_overlay.cpp`) рендериться всередині вкладки EDPE через C-міст `EdpeUiApi` (`include/edpe_plugin_abi.h`), щоб уникнути дублювання Dear ImGui між DLL.

### 6.1 Сумісність з `EdpeUiApi` v2 та мінімальне розширення v3

У `include/edpe_plugin_abi.h` версія **`EDPE_UI_API_VERSION_V2 = 2`** надає: `text`, `textDisabled`, `separator`, `sameLine`, `button`, `checkbox`, `sliderFloat`, `combo`, `beginDisabled`, `endDisabled`. Поточна `ValidateUiApi()` (`include/edpe_plugin_abi.h:60–82`) приймає лише версії `1` або `2`.

Тому у **Phase 5.3** `include/edpe_plugin_abi.h` розширюється константою `EDPE_UI_API_VERSION_V3 = 3u` і оновленою `ValidateUiApi()` (яка приймає `1`, `2`, `3` та перевіряє non-null для нових полів при `uiAbiVersion >= 3`), а `RenderEdmpUi()` працює у **двох режимах (fail-open)**:

1. **Базовий режим (`uiAbiVersion == 2`, працює без змін у EDPE):**
   - **Шапка та селектор провайдера:** `combo` вибору активного провайдера (`YouTube Music`, `Spotify`, `Apple Music`, `Legacy IPC`), індикатор статусу підключення/авторизації.
   - **Auth-панель** (при `AuthStatus != Authenticated`): статус, Device Code (`user_code` + `verification_uri`), кнопки «Open in Browser» (`ShellExecuteW`) та «Copy Code/URL» (Win32 clipboard), кнопка «Retry / Cancel».
   - **Now Playing:** назва, виконавець, альбом, час (`mm:ss / mm:ss`), слайдер перемотування (`sliderFloat`, активний при `SupportsSeek`), кнопки `Prev` / `Play-Pause` / `Next`, перемикачі `Repeat` / `Shuffle`, кнопки `Like` / `Dislike` (`SupportsLikes`).
   - **Queue (компактний режим):** пагінований список кнопками `Prev Page` / `Next Page` та `Play` на елементі (`SupportsQueueEdit`).
   - **Provider Settings:** динамічний рендер із `CopySettingsSchema()` (`checkbox` для `Bool`, `sliderFloat` для `Float`/`Int`, `combo` для `Enum`).
   - **Існуючі секції EDMP:** Wwise Telemetry, Multi-Bus Mixer, `AutoEnvReverb`, Spatial 5.1/7.1/9.1, `HijackManager` / Source Auditor — залишаються незмінними.

2. **Розширений режим (`uiAbiVersion >= 3`, опціональне розширення `EdpeUiApi` у EDPE):**
   - `bool (*inputText)(const char* label, char* buf, size_t bufSize)` — поле пошуку (`SupportsSearch`) та ручне введення токена авторизації.
   - `bool (*beginTabBar)(const char* id)` / `void (*endTabBar)()` / `bool (*beginTabItem)(const char* label)` / `void (*endTabItem)()` — вкладки `Now Playing` / `Queue` / `Search & Browse` / `Lyrics` / `Provider Settings` / `Wwise & Spatial`.
   - `bool (*beginChild)(const char* id, float width, float height, bool border)` / `void (*endChild)()` — прокручувані списки Queue, Search/Browse та Lyrics.
   - `uint64_t (*uploadRgbaTexture)(const uint8_t* rgba, uint32_t width, uint32_t height)` / `void (*releaseTexture)(uint64_t texId)` / `void (*image)(uint64_t texId, float width, float height)` — відображення обкладинок (`SupportsArtwork`) на D3D11-пристрої EDPE.

### 6.2 Правила Capability-Gating у UI

| Capability | Поведінка UI, коли біт = `1` | Поведінка UI, коли біт = `0` |
| :--- | :--- | :--- |
| `SupportsSeek` | Інтерактивний seek-слайдер | Текстовий прогрес `mm:ss / mm:ss` (read-only) |
| `SupportsQueueEdit` | Вкладка/секція Queue з Play/Remove/Move/Clear | Секція Queue прихована або read-only |
| `SupportsSearch` | Поле пошуку (`inputText` у v3) та список результатів | Пошук приховано |
| `SupportsLibrary` | Секції Home / Library / Playlists / Liked | Секція Browse прихована |
| `SupportsLyrics` | Панель синхронізованих/текстових слів | Вкладка Lyrics прихована |
| `SupportsArtwork` | Завантаження текстури обкладинки (`EdpeUiApi` v3) | Обкладинка не запитується і не рендериться |
| `SupportsLikes` | Кнопки Like / Dislike активні | Кнопки Like / Dislike приховані |
| `SupportsSponsorBlock` | Налаштування категорій SponsorBlock у Settings | Приховано |
| `SupportsEq` | Пресети/смуги EQ у Settings | Приховано |
| `SupportsOfflineCache` | Налаштування ліміту кешу та кнопка очищення | Приховано |
| `SupportsConnectDevice` | Індикатор Connect-пристрою та синхронізація remote volume | Приховано |

Для тимчасово недоступних контролів (провайдер не авторизований або перемикається) використовується `HasUiDisabledScope(ui)` (`ui->beginDisabled(true)` / `ui->endDisabled()`). Усі `Copy*Snapshot()` викликаються з `thread_local` буферами та `in_out_gen` — **нуль per-frame heap-алокацій** у стабільному режимі.

---

## 7. Зберігання стану, авторизація та безпека

### 7.1 Ізольована структура каталогів

Кожен провайдер отримує власний ізольований каталог даних, що формується C++ хостом і передається в `EdmpProviderInitConfig::data_dir_utf8`:

```text
%APPDATA%\EDMP\
└── providers\
    ├── ytm\
    │   ├── vault.bin               # зашифровані OAuth-токени / credentials
    │   ├── settings.json           # не-секретні налаштування (якість, EQ, SponsorBlock)
    │   └── cache\                  # обмежений LRU-кеш (аудіо/обкладинки/тексти)
    ├── spotify\
    │   ├── vault.bin
    │   ├── settings.json
    │   └── cache\
    └── apple_music\
        ├── vault.bin
        ├── settings.json
        └── cache\
```

- Базовий шлях резолвиться через `SHGetKnownFolderPath(FOLDERID_RoamingAppData, ...)` (Windows і Wine/Proton prefix); існуючий `edmp.ini` залишається поруч із `EDMP.dll` (`GetConfigPath()` у `src/dllmain.cpp`).
- Провайдеру **заборонено** читати або писати файли поза переданим `data_dir_utf8`.

### 7.2 Авторизація без WebView усередині гри

Вбудовування WebView2 або CEF у `EliteDangerous64.exe` **заборонено** через конфлікти з D3D11/DXVK swapchain, EDPE-оверлеєм та Proton/Wine. Допустимі три механізми:

1. **OAuth 2.0 Device Code Flow (пріоритетний для YTM):** провайдер отримує `verification_uri` і `user_code`, передає їх в `EdmpAuthState`; гравець натискає «Open in Browser» (`ShellExecuteW`) або «Copy URL» і завершує вхід у системному браузері.
2. **External Browser + Local Loopback Callback (для OAuth PKCE у Spotify або локальної сторінки авторизації MusicKit для Apple Music `[NEEDS REPO VERIFICATION]`):** провайдер тимчасово відкриває TCP-лістенер лише на `127.0.0.1:0` (ephemeral port, ніколи `0.0.0.0`), генерує криптографічний `state` (+ PKCE `code_verifier`, якщо застосовно), відкриває URL у зовнішньому браузері й автоматично закриває лістенер після callback або таймауту (`<= 180 s`).
3. **Manual Token / Vault Import (fallback для Wine/Proton або headless-сценаріїв):** користувач вводить/імпортує токен через `EDMP_CMD_SUBMIT_TOKEN` або зовнішню CLI-утиліту.

### 7.3 Шифрування Vault (Windows + Wine/Proton)

- **Нативна Windows:** `vault.bin` шифрується через Windows DPAPI (`CryptProtectData` з `CRYPTPROTECT_UI_FORBIDDEN` та додатковою ентропією `"EDMP-ProviderVault-v1:<provider_id>"`). Ключ прив'язаний до поточного облікового запису Windows.
- **Wine / Proton:** середовище визначається перевіркою експорту `wine_get_version` у `ntdll.dll`. Оскільки DPAPI у деяких версіях Wine/Proton нестабільний між оновленнями prefix, використовується **`XChaCha20-Poly1305`** із 256-бітним ключем у файлі `vault.key` (обмежені права доступу в тому ж каталозі провайдера). *Обмеження безпеки:* зберігання ключа поруч із `vault.bin` у тому ж Wine-профілі забезпечує лише best-effort захист від випадкового витоку/читання тексту, а не криптографічну ізоляцію від локальних процесів того самого користувача; у UI показується відповідне інформаційне попередження (без показу ключа).
- Запис `vault.bin` і `settings.json` у Rust-провайдерах виконується атомарно через запис у `.tmp` + `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)` (на відміну від `SaveConfig` у `src/config.cpp`, який використовує `std::filesystem::rename` із fallback).

### 7.4 Політика Redaction для логів

Усі повідомлення через `EdmpHostCallbacks::on_log` та `WwiseRecon::LogLine`:
- **Заборонено** логувати `Authorization`, `Cookie`, `Set-Cookie`, `X-Goog-AuthUser`, `Media-User-Token`, `Music-User-Token`, `access_token`, `refresh_token`, `id_token`, `client_secret`, `code_verifier`, `device_code`, а також підписані query-параметри stream URL (`sig`, `s`, `n`, `token`, `key`, `expire`).
- C++ хост обрізає рядки `on_log` до `512` байт і замінює `\r`/`\n` на пробіли перед записом у `edmp_recon.log`.

---

## 8. Карта файлів для реалізації (Phase 5.1–5.3)

| Під-етап | Дія | Файли | Призначення |
| :--- | :--- | :--- | :--- |
| **5.1** | Створити | `include/edmp/provider_abi.h` | Версіонований C-ABI v1 (`docs/music_provider_abi.md`) |
| **5.1** | Створити | `src/audio_source.h`, `src/audio_source.cpp` | `IAudioSource`, `InProcessAudioSource`, адаптер `IpcAudioReceiver` |
| **5.1** | Створити | `src/media_provider.h` | `IMediaProvider`, `ProviderCapabilities`, структури снапшотів |
| **5.1** | Створити | `src/provider_registry.h`, `src/provider_registry.cpp` | `ProviderRegistry` (lock-free `slots_`, `lifecycle_worker_`, `SwitchProvider`, карантин кілець) |
| **5.1** | Створити | `src/c_abi_provider_adapter.h`, `src/c_abi_provider_adapter.cpp` | C++ обгортка над `EdmpProviderVTable` + immortal `CallbackGate` |
| **5.1** | Створити | `src/ipc_legacy_provider.h`, `src/ipc_legacy_provider.cpp` | Перехідний адаптер над `IpcAudioReceiver` + `IpcControlServer` |
| **5.1** | Створити | `tests/test_provider_abi.cpp` | `static_assert` ABI, `MockProviderVTable`, тести перемикання, `Panicked`, `Timeout`, `Shutdown(true)` |
| **5.1** | Змінити | `src/audio_ring_buffer.h`, `src/audio_source_plugin.cpp`, `src/edmp_engine.h/.cpp`, `src/dllmain.cpp`, `src/config.h/.cpp`, `CMakeLists.txt` | `OwnedSpscAudioRing::View() const` (non-copyable), `PumpSharedTick` sync `stream_generation` у `RingInactive`, `EdmpEngine::SwapAudioRing()`, інтеграція `ProviderRegistry`, `active_provider` у `edmp.ini` |
| **5.2** | Створити | `providers/Cargo.toml`, `providers/edmp-provider-abi/`, `providers/edmp-dsp/`, `providers/edmp-provider-ytm/` | Rust workspace і порт `ytm-rs` у `staticlib` (`panic = "unwind"`) |
| **5.2** | Змінити | `CMakeLists.txt`, `.github/workflows/CI.yml` | Прапори `EDMP_ENABLE_PROVIDER_*` (default `OFF`), лінкування `staticlib`, Rust CI job |
| **5.3** | Створити | `include/edmp/audio_ring_abi.h` | Перенесений `AudioRingHeader` (`192 B`) без IPC-констант |
| **5.3** | Змінити | `include/edpe_plugin_abi.h`, `src/imgui_overlay.h/.cpp`, `src/dllmain.cpp`, `CMakeLists.txt` | `EdpeUiApi` v3 (`ValidateUiApi`), capability-driven UI, переведення `F8`/`F9`/`F10` і `RenderEdmpImGuiTab` |
| **5.3** | Видалити | `include/edmp/ipc_protocol.h`, `src/ipc_audio_receiver.*`, `src/ipc_control_server.*`, `src/ipc_legacy_provider.*` | Повне видалення десктопного IPC після паритету `ytm-rs` |
