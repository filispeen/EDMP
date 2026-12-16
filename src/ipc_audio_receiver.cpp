#include "ipc_audio_receiver.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace edmp {

IpcAudioReceiver::~IpcAudioReceiver() { Close(); }

bool IpcAudioReceiver::Open(std::uint32_t default_sample_rate, std::uint32_t capacity_frames) {
    Close();

    if (capacity_frames == 0u || (capacity_frames & (capacity_frames - 1u)) != 0u ||
        capacity_frames > (1u << 20u)) {
        return false;
    }
    if (default_sample_rate < 8000u || default_sample_rate > 384000u) {
        default_sample_rate = 48000u;
    }

#ifdef _WIN32
    const std::size_t total_bytes =
        ipc::AudioRingTotalBytes(capacity_frames, ipc::kDefaultChannels);
    const DWORD size_high = static_cast<DWORD>((total_bytes >> 32u) & 0xFFFFFFFFu);
    const DWORD size_low = static_cast<DWORD>(total_bytes & 0xFFFFFFFFu);

    HANDLE hMap = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, size_high,
                                       size_low, ipc::kAudioRingNameW);
    if (!hMap) {
        return false;
    }

    const bool already_existed = (::GetLastError() == ERROR_ALREADY_EXISTS);
    void* ptr = ::MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, total_bytes);
    if (!ptr) {
        ::CloseHandle(hMap);
        return false;
    }

    auto* hdr = static_cast<ipc::AudioRingHeader*>(ptr);
    auto* samples = reinterpret_cast<float*>(static_cast<std::uint8_t*>(ptr) +
                                             sizeof(ipc::AudioRingHeader));

    if (!already_existed || hdr->magic != ipc::kAudioRingMagic ||
        hdr->version != ipc::kAudioRingVersion || hdr->channels != ipc::kDefaultChannels ||
        hdr->capacity_frames != capacity_frames || hdr->sample_rate == 0u) {
        SpscAudioRingView::InitializeHeader(hdr, default_sample_rate, capacity_frames);
    }

    mapping_handle_ = hMap;
    mapped_view_ = ptr;
    view_ = SpscAudioRingView(hdr, samples);
    return view_.IsValid();
#else
    (void)default_sample_rate;
    (void)capacity_frames;
    return false;
#endif
}

void IpcAudioReceiver::Close() noexcept {
    view_ = SpscAudioRingView{};
#ifdef _WIN32
    if (mapped_view_) {
        ::UnmapViewOfFile(mapped_view_);
        mapped_view_ = nullptr;
    }
    if (mapping_handle_) {
        ::CloseHandle(static_cast<HANDLE>(mapping_handle_));
        mapping_handle_ = nullptr;
    }
#endif
}

bool IpcAudioReceiver::IsProducerAlive(std::uint64_t now_ms,
                                       std::uint32_t timeout_ms) const noexcept {
    if (!view_.IsValid()) {
        return false;
    }
    const auto* hdr = view_.Header();
    const std::uint32_t flags = hdr->flags.load(std::memory_order_acquire);
    if ((flags & ipc::kAudioFlagActive) == 0u || (flags & ipc::kAudioFlagPaused) != 0u) {
        return false;
    }
    const std::uint64_t last_hb = hdr->producer_heartbeat_ms.load(std::memory_order_acquire);
    if (last_hb == 0u || now_ms < last_hb) {
        return now_ms <= last_hb && last_hb > 0u;
    }
    return (now_ms - last_hb) <= timeout_ms;
}

}  // namespace edmp
