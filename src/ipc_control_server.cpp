#include "ipc_control_server.h"
#include "wwise_recon.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace edmp {
namespace {

constexpr std::size_t kMaxOutgoingQueue = 64u;
constexpr std::size_t kMaxFieldBytes = 512u;

std::string EscapeJsonString(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8u);
    for (char ch : input) {
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(ch) >= 0x20u) {
                    out.push_back(ch);
                }
                break;
        }
    }
    return out;
}

class MiniJsonObjectParser {
public:
    explicit MiniJsonObjectParser(std::string_view src) : src_(src) {}

    bool Parse(const std::function<void(std::string_view key, std::string_view str_val,
                                        std::optional<std::uint64_t> uint_val,
                                        std::optional<double> num_val)>& on_field) {
        SkipWs();
        if (!Consume('{')) {
            return false;
        }
        SkipWs();
        if (Consume('}')) {
            SkipWs();
            return pos_ == src_.size();
        }

        while (pos_ < src_.size()) {
            SkipWs();
            std::string key;
            if (!ParseString(key)) {
                return false;
            }
            SkipWs();
            if (!Consume(':')) {
                return false;
            }
            SkipWs();

            if (pos_ >= src_.size()) {
                return false;
            }

            const char c = src_[pos_];
            if (c == '"') {
                std::string val;
                if (!ParseString(val)) {
                    return false;
                }
                on_field(key, val, std::nullopt, std::nullopt);
            } else if (std::isdigit(static_cast<unsigned char>(c))) {
                std::optional<std::uint64_t> uint_num;
                double dbl_num = 0.0;
                if (!ParseNumber(uint_num, dbl_num)) {
                    return false;
                }
                on_field(key, {}, uint_num, dbl_num);
            } else if (c == 't' || c == 'f' || c == 'n' || c == '-') {
                if (!SkipPrimitive()) {
                    return false;
                }
            } else {
                // Reject nested objects/arrays in control protocol lines
                return false;
            }

            SkipWs();
            if (Consume(',')) {
                continue;
            }
            if (Consume('}')) {
                SkipWs();
                return pos_ == src_.size();
            }
            return false;
        }
        return false;
    }

private:
    void SkipWs() noexcept {
        while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
    }

    bool Consume(char expected) noexcept {
        if (pos_ < src_.size() && src_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool ParseString(std::string& out) {
        if (!Consume('"')) {
            return false;
        }
        out.clear();
        while (pos_ < src_.size()) {
            const char ch = src_[pos_++];
            if (ch == '"') {
                return true;
            }
            if (ch == '\\') {
                if (pos_ >= src_.size()) {
                    return false;
                }
                const char esc = src_[pos_++];
                char decoded = esc;
                switch (esc) {
                    case '"':
                    case '\\':
                    case '/':
                        decoded = esc;
                        break;
                    case 'n':
                        decoded = '\n';
                        break;
                    case 'r':
                        decoded = '\r';
                        break;
                    case 't':
                        decoded = '\t';
                        break;
                    case 'b':
                        decoded = '\b';
                        break;
                    case 'f':
                        decoded = '\f';
                        break;
                    case 'u': {
                        if (pos_ + 4u > src_.size()) {
                            return false;
                        }
                        std::uint32_t cp = 0;
                        const auto [ptr, ec] =
                            std::from_chars(src_.data() + pos_, src_.data() + pos_ + 4u, cp, 16);
                        if (ec != std::errc{} || ptr != src_.data() + pos_ + 4u) {
                            return false;
                        }
                        pos_ += 4u;
                        decoded = (cp >= 0x20u && cp < 0x7Fu) ? static_cast<char>(cp) : '?';
                        break;
                    }
                    default:
                        return false;
                }
                if (out.size() < kMaxFieldBytes) {
                    out.push_back(decoded);
                }
            } else {
                if (static_cast<unsigned char>(ch) < 0x20u) {
                    return false;
                }
                if (out.size() < kMaxFieldBytes) {
                    out.push_back(ch);
                }
            }
        }
        return false;
    }

    bool ParseNumber(std::optional<std::uint64_t>& out_uint, double& out_double) noexcept {
        const std::size_t start = pos_;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
        if (pos_ == start) {
            return false;
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            const std::size_t frac_start = pos_;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                ++pos_;
            }
            if (pos_ == frac_start) {
                return false;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                ++pos_;
            }
            const std::size_t exp_start = pos_;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                ++pos_;
            }
            if (pos_ == exp_start) {
                return false;
            }
        }

        if (!is_float) {
            std::uint64_t u = 0;
            const auto [ptr, ec] =
                std::from_chars(src_.data() + start, src_.data() + pos_, u, 10);
            if (ec != std::errc{} || ptr != src_.data() + pos_) {
                return false;
            }
            out_uint = u;
            out_double = static_cast<double>(u);
            return true;
        }

        out_uint = std::nullopt;
        const auto [ptr, ec] =
            std::from_chars(src_.data() + start, src_.data() + pos_, out_double);
        return ec == std::errc{} && ptr == src_.data() + pos_;
    }

    bool SkipPrimitive() noexcept {
        const std::size_t start = pos_;
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ',' || c == '}' || std::isspace(static_cast<unsigned char>(c))) {
                break;
            }
            ++pos_;
        }
        const std::string_view token = src_.substr(start, pos_ - start);
        if (token == "true" || token == "false" || token == "null") {
            return true;
        }
        // Negative integer/float number
        if (token.size() > 1u && token.front() == '-') {
            double ignored = 0.0;
            const auto [ptr, ec] =
                std::from_chars(token.data(), token.data() + token.size(), ignored);
            return ec == std::errc{} && ptr == token.data() + token.size() &&
                   std::isfinite(ignored);
        }
        return false;
    }

    std::string_view src_;
    std::size_t pos_ = 0;
};

}  // namespace

PlaybackState ParsePlaybackState(std::string_view s) noexcept {
    if (s == "playing") {
        return PlaybackState::Playing;
    }
    if (s == "paused") {
        return PlaybackState::Paused;
    }
    return PlaybackState::Stopped;
}

const char* PlaybackStateToString(PlaybackState state) noexcept {
    switch (state) {
        case PlaybackState::Playing:
            return "playing";
        case PlaybackState::Paused:
            return "paused";
        case PlaybackState::Stopped:
        default:
            return "stopped";
    }
}

std::optional<ParsedControlMessage> ParseControlMessageLine(std::string_view line) {
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    if (line.empty() || line.size() > ipc::kMaxControlLineBytes) {
        return std::nullopt;
    }

    ParsedControlMessage msg{};
    MiniJsonObjectParser parser(line);
    const bool ok = parser.Parse(
        [&](std::string_view key, std::string_view str_val, std::optional<std::uint64_t> uint_val,
            std::optional<double> num_val) {
            // Allow-list strictly public metadata fields (Invariant 6)
            if (key == "type" && !num_val.has_value()) {
                msg.type = std::string(str_val);
            } else if (key == "title" && !num_val.has_value()) {
                msg.metadata.title = std::string(str_val);
            } else if (key == "artist" && !num_val.has_value()) {
                msg.metadata.artist = std::string(str_val);
            } else if (key == "album" && !num_val.has_value()) {
                msg.metadata.album = std::string(str_val);
            } else if (key == "state" && !num_val.has_value()) {
                msg.metadata.state = ParsePlaybackState(str_val);
            } else if (key == "duration_ms" && uint_val.has_value()) {
                msg.metadata.duration_ms = *uint_val;
            } else if (key == "position_ms" && uint_val.has_value()) {
                msg.metadata.position_ms = *uint_val;
            } else if (key == "volume" && num_val.has_value() && std::isfinite(*num_val)) {
                msg.metadata.volume = std::clamp(static_cast<float>(*num_val), 0.0f, 1.0f);
            }
        });

    if (!ok || (msg.type != "now_playing" && msg.type != "state_changed")) {
        return std::nullopt;
    }
    return msg;
}

std::string SerializeControlCommand(const ControlCommand& cmd) {
    std::ostringstream oss;
    switch (cmd.type) {
        case ControlCommandType::PlayPause:
            oss << "{\"cmd\":\"play_pause\"}\n";
            break;
        case ControlCommandType::Next:
            oss << "{\"cmd\":\"next\"}\n";
            break;
        case ControlCommandType::Prev:
            oss << "{\"cmd\":\"prev\"}\n";
            break;
        case ControlCommandType::SeekMs:
            oss << "{\"cmd\":\"seek_ms\",\"value\":" << cmd.seek_ms << "}\n";
            break;
        case ControlCommandType::SetVolume: {
            const float clamped =
                std::isfinite(cmd.volume) ? std::clamp(cmd.volume, 0.0f, 1.0f) : 0.0f;
            oss << "{\"cmd\":\"set_volume\",\"value\":" << std::fixed << std::setprecision(3)
                << clamped << "}\n";
            break;
        }
        case ControlCommandType::StatusUpdate:
            oss << "{\"type\":\"edmp_status\",\"bus\":\"" << EscapeJsonString(cmd.active_bus)
                << "\"}\n";
            break;
    }
    return oss.str();
}

IpcControlServer::~IpcControlServer() { Stop(); }

bool IpcControlServer::Start(MetadataCallback on_metadata) {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        on_metadata_ = std::move(on_metadata);
    }

#ifdef _WIN32
    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!stop_event_ || !wake_event_) {
        if (stop_event_) {
            ::CloseHandle(static_cast<HANDLE>(stop_event_));
            stop_event_ = nullptr;
        }
        if (wake_event_) {
            ::CloseHandle(static_cast<HANDLE>(wake_event_));
            wake_event_ = nullptr;
        }
        running_.store(false, std::memory_order_release);
        return false;
    }
    worker_ = std::thread(&IpcControlServer::ServerLoop, this);
#endif
    return true;
}

void IpcControlServer::Stop(bool process_terminating) {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
#ifdef _WIN32
    if (stop_event_) {
        ::SetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (worker_.joinable()) {
        if (process_terminating) {
            worker_.detach();
        } else {
            worker_.join();
        }
    }
    if (!process_terminating) {
        void* wake_to_close = nullptr;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            wake_to_close = wake_event_;
            wake_event_ = nullptr;
            on_metadata_ = nullptr;
        }
        if (stop_event_) {
            ::CloseHandle(static_cast<HANDLE>(stop_event_));
            stop_event_ = nullptr;
        }
        if (wake_to_close) {
            ::CloseHandle(static_cast<HANDLE>(wake_to_close));
        }
    }
#else
    if (!process_terminating) {
        std::lock_guard<std::mutex> lk(state_mutex_);
        on_metadata_ = nullptr;
    }
#endif
    client_connected_.store(false, std::memory_order_release);
}

void IpcControlServer::EnqueueCommand(const ControlCommand& cmd) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (outgoing_queue_.size() >= kMaxOutgoingQueue) {
        outgoing_queue_.pop_front();
    }
    outgoing_queue_.push_back(SerializeControlCommand(cmd));
#ifdef _WIN32
    if (wake_event_) {
        ::SetEvent(static_cast<HANDLE>(wake_event_));
    }
#endif
}

bool IpcControlServer::HandleIncomingLine(std::string_view line) {
    const auto parsed = ParseControlMessageLine(line);
    if (!parsed.has_value()) {
        return false;
    }

    MetadataCallback cb_copy;
    TrackMetadata snapshot;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (parsed->type == "now_playing") {
            const std::optional<float> prev_vol = latest_metadata_.volume;
            latest_metadata_ = parsed->metadata;
            if (!latest_metadata_.volume.has_value()) {
                latest_metadata_.volume = prev_vol;
            }
        } else if (parsed->type == "state_changed") {
            latest_metadata_.state = parsed->metadata.state;
            latest_metadata_.position_ms = parsed->metadata.position_ms;
            if (parsed->metadata.volume.has_value()) {
                latest_metadata_.volume = parsed->metadata.volume;
            }
        }
        snapshot = latest_metadata_;
        cb_copy = on_metadata_;
    }

    if (cb_copy) {
        cb_copy(snapshot);
    }
    return true;
}

TrackMetadata IpcControlServer::LatestMetadata() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return latest_metadata_;
}

void IpcControlServer::CopyLatestMetadata(TrackMetadata& out) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    out.title.assign(latest_metadata_.title);
    out.artist.assign(latest_metadata_.artist);
    out.album.assign(latest_metadata_.album);
    out.duration_ms = latest_metadata_.duration_ms;
    out.position_ms = latest_metadata_.position_ms;
    out.state = latest_metadata_.state;
    out.volume = latest_metadata_.volume;
}

std::size_t IpcControlServer::PendingOutgoingCount() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return outgoing_queue_.size();
}

std::optional<std::string> IpcControlServer::PopOutgoingLocked() {
    if (outgoing_queue_.empty()) {
        return std::nullopt;
    }
    std::string front = std::move(outgoing_queue_.front());
    outgoing_queue_.pop_front();
    return front;
}

void IpcControlServer::ServerLoop() {
#ifdef _WIN32
    HANDLE hStop = static_cast<HANDLE>(stop_event_);
    HANDLE hWake = static_cast<HANDLE>(wake_event_);
    HANDLE hReadEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE hWriteEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hReadEvent || !hWriteEvent) {
        if (hReadEvent) {
            ::CloseHandle(hReadEvent);
        }
        if (hWriteEvent) {
            ::CloseHandle(hWriteEvent);
        }
        return;
    }

    auto drain_outgoing = [&](HANDLE hPipe) -> bool {
        for (;;) {
            std::optional<std::string> out_msg;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                out_msg = PopOutgoingLocked();
            }
            if (!out_msg.has_value()) {
                return true;
            }
            OVERLAPPED wov{};
            wov.hEvent = hWriteEvent;
            ::ResetEvent(hWriteEvent);
            DWORD written = 0;
            BOOL wok = ::WriteFile(hPipe, out_msg->data(), static_cast<DWORD>(out_msg->size()),
                                   &written, &wov);
            if (!wok && ::GetLastError() == ERROR_IO_PENDING) {
                HANDLE waits[2] = {hStop, hWriteEvent};
                if (::WaitForMultipleObjects(2, waits, FALSE, 200) == WAIT_OBJECT_0 + 1) {
                    wok = ::GetOverlappedResult(hPipe, &wov, &written, FALSE);
                } else {
                    ::CancelIoEx(hPipe, &wov);
                    DWORD dummy = 0;
                    ::GetOverlappedResult(hPipe, &wov, &dummy, TRUE);
                    wok = FALSE;
                }
            }
            if (!wok) {
                return false;
            }
        }
    };

    while (running_.load(std::memory_order_acquire)) {
        HANDLE hPipe = ::CreateNamedPipeW(
            ipc::kControlPipeNameW,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            static_cast<DWORD>(ipc::kMaxControlLineBytes * 2u),
            static_cast<DWORD>(ipc::kMaxControlLineBytes * 2u),
            0,
            nullptr);
        if (hPipe == INVALID_HANDLE_VALUE) {
            ::WaitForSingleObject(hStop, 250);
            continue;
        }

        OVERLAPPED cov{};
        cov.hEvent = hReadEvent;
        ::ResetEvent(hReadEvent);

        BOOL connected = ::ConnectNamedPipe(hPipe, &cov);
        if (!connected) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {hStop, hReadEvent};
                const DWORD w = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w != WAIT_OBJECT_0 + 1) {
                    ::CancelIoEx(hPipe, &cov);
                    DWORD dummy = 0;
                    ::GetOverlappedResult(hPipe, &cov, &dummy, TRUE);
                    ::CloseHandle(hPipe);
                    break;
                }
                DWORD dummy = 0;
                connected = ::GetOverlappedResult(hPipe, &cov, &dummy, FALSE);
            } else if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            }
        }

        if (!connected) {
            ::CloseHandle(hPipe);
            ::WaitForSingleObject(hStop, 50);
            continue;
        }

        const std::uint64_t connected_at_ms = WwiseRecon::NowMonotonicMs();
        client_connected_.store(true, std::memory_order_release);
        std::string read_accum;
        bool discard_until_newline = false;
        char chunk[1024];

        auto process_read_chunk = [&](DWORD bytes_read) {
            std::string_view incoming(chunk, bytes_read);
            if (discard_until_newline) {
                const std::size_t nl = incoming.find('\n');
                if (nl == std::string_view::npos) {
                    return;
                }
                incoming.remove_prefix(nl + 1u);
                discard_until_newline = false;
            }
            read_accum.append(incoming.data(), incoming.size());
            std::size_t nl = 0;
            while ((nl = read_accum.find('\n')) != std::string::npos) {
                const std::string line = read_accum.substr(0, nl);
                read_accum.erase(0, nl + 1u);
                HandleIncomingLine(line);
            }
            if (read_accum.size() > ipc::kMaxControlLineBytes) {
                read_accum.clear();
                discard_until_newline = true;
            }
        };

        OVERLAPPED rov{};
        bool read_pending = false;

        auto cancel_pending_read = [&]() {
            if (read_pending) {
                ::CancelIoEx(hPipe, &rov);
                DWORD cancelled_bytes = 0;
                ::GetOverlappedResult(hPipe, &rov, &cancelled_bytes, TRUE);
                read_pending = false;
            }
        };

        while (running_.load(std::memory_order_acquire)) {
            if (!drain_outgoing(hPipe)) {
                cancel_pending_read();
                break;
            }

            if (!read_pending) {
                rov = OVERLAPPED{};
                rov.hEvent = hReadEvent;
                ::ResetEvent(hReadEvent);
                DWORD bytes_read = 0;
                BOOL rok = ::ReadFile(hPipe, chunk, sizeof(chunk), &bytes_read, &rov);
                if (rok) {
                    if (bytes_read == 0u) {
                        break;
                    }
                    process_read_chunk(bytes_read);
                    continue;
                }
                if (::GetLastError() == ERROR_IO_PENDING) {
                    read_pending = true;
                } else {
                    break;
                }
            }

            // Drain any command enqueued right between ReadFile and wait
            if (!drain_outgoing(hPipe)) {
                cancel_pending_read();
                break;
            }

            HANDLE waits[3] = {hStop, hReadEvent, hWake};
            const DWORD w = ::WaitForMultipleObjects(3, waits, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) {
                cancel_pending_read();
                break;
            }
            if (w == WAIT_OBJECT_0 + 2) {
                // New outgoing command arrived — loop to drain_outgoing immediately while read stays pending
                continue;
            }
            if (w == WAIT_OBJECT_0 + 1) {
                read_pending = false;
                DWORD bytes_read = 0;
                if (!::GetOverlappedResult(hPipe, &rov, &bytes_read, FALSE) || bytes_read == 0u) {
                    break;
                }
                process_read_chunk(bytes_read);
                continue;
            }

            cancel_pending_read();
            break;
        }

        cancel_pending_read();
        client_connected_.store(false, std::memory_order_release);
        ::DisconnectNamedPipe(hPipe);
        ::CloseHandle(hPipe);
        if (running_.load(std::memory_order_acquire) &&
            (WwiseRecon::NowMonotonicMs() - connected_at_ms) < 50u) {
            ::WaitForSingleObject(hStop, 50);
        }
    }

    ::CloseHandle(hReadEvent);
    ::CloseHandle(hWriteEvent);
#endif
}

}  // namespace edmp
