#pragma once

#include "drawing_policy.h"
#include "gif/lvgl_gif.h"

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>

class LcdDisplay;

// One per CoreS3 display. MCP, clock, music and touch mutations are serialized
// on the application task. One low-priority downloader consumes a latest-only slot.
class DrawingOverlay {
public:
    explicit DrawingOverlay(LcdDisplay& lcd) : lcd_(lcd) {}
    static void* operator new(size_t bytes, const std::nothrow_t&) noexcept;
    static void operator delete(void* ptr) noexcept;

    void RegisterTools(std::function<bool()> music_active);
    bool IsBusy() const;
    uint32_t VisibleGeneration() const;
    void DismissByTouch(uint32_t generation);
    void Clear();
    void Tick();
    void Shutdown();

private:
    struct Request {
        char url[drawing::kMaxUrlBytes + 1];
        char format[4];
        char title[drawing::kMaxTitleBytes + 1];
        int duration_s;
        uint32_t generation;
    };
    struct FreeBytes {
        void operator()(uint8_t* ptr) const;
    };
    using Bytes = std::unique_ptr<uint8_t, FreeBytes>;

    bool Enqueue(const std::string& url, const std::string& format, const std::string& title,
                 int duration_s);
    bool Current(uint32_t generation) const;
    static void Task(void* arg);
    void Run();
    Bytes Download(const Request& request, size_t& size);
    bool RenderLocked(const Request& request, Bytes data, size_t size);
    void ResetViewLocked();

    LcdDisplay& lcd_;
    // Never hold this mutex across HTTP, decoding, or acquisition of DisplayLockGuard.
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    drawing::Lifecycle state_;
    Request latest_{};
    bool pending_ = false;
    bool running_ = false;
    bool shutting_down_ = false;

    // Only accessed under DisplayLockGuard. Descriptor addresses remain stable
    // from lv_image_set_src through widget deletion and cache eviction.
    lv_obj_t* root_ = nullptr;
    lv_image_dsc_t png_source_{};
    Bytes bytes_;
    std::optional<LvglGif> gif_;
};
