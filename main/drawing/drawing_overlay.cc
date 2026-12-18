#include "drawing_overlay.h"

#include "board.h"
#include "lcd_display.h"
#include "lvgl_font.h"
#include "mcp_server.h"

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <http.h>
#include <sdkconfig.h>
#include <src/misc/cache/instance/lv_image_cache.h>
#include <cstdlib>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#endif

#if LV_USE_LODEPNG
#define LODEPNG_NO_COMPILE_CPP
#include <src/libs/lodepng/lodepng.h>
#endif

namespace {
constexpr const char* kTag = "Drawing";
constexpr int kReadTimeoutMs = 5000;
constexpr int kTotalTimeoutMs = 20000;
constexpr int kStackBytes = 16 * 1024;
constexpr int kPriority = 2;

int64_t NowMs() { return esp_timer_get_time() / 1000; }

void* Allocate(size_t size) {
#ifdef ESP_PLATFORM
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return std::malloc(size);
#endif
}

std::string_view MediaPrefix() {
#ifndef ESP_PLATFORM
    if (const char* prefix = std::getenv("XIAOZHI_SIM_DRAWING_URL_PREFIX")) {
        return prefix;
    }
#endif
    return CONFIG_CORES3_DRAWING_URL_PREFIX;
}

// LVGL's LodePNG returns a draw buffer, NOT a raw malloc'ed RGBA array. Decode
// exactly once, while holding the LVGL allocator lock, then reuse the bounded
// input allocation for the native pixels. No re-inflate on cat/status redraws.
bool DecodePngLocked(uint8_t* bytes, size_t size, lv_image_dsc_t& image) {
#if LV_USE_LODEPNG
    static_assert(320 * 240 * 4 <= drawing::kMaxBytes);
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    // The 1 MiB CoreS3 LVGL pool also holds the running cat. IDAT, scanlines
    // and conversion buffers need extra transient headroom. No widgets or
    // persistent LVGL allocations are created until this scratch pool is gone.
    constexpr size_t kScratch = 1024 * 1024;
    std::unique_ptr<void, decltype(&std::free)> scratch(Allocate(kScratch), &std::free);
    if (!scratch) {
        return false;
    }
    auto pool = lv_mem_add_pool(scratch.get(), kScratch);
    if (!pool) {
        return false;
    }
#endif
    unsigned char* decoded = nullptr;
    unsigned width = 0, height = 0;
    LodePNGState state;
    lodepng_state_init(&state);
    state.decoder.zlibsettings.max_output_size = 320 * 240 * 4 + 1024;
#ifdef LODEPNG_COMPILE_ANCILLARY_CHUNKS
    state.decoder.read_text_chunks = 0;
    state.decoder.max_icc_size = 64 * 1024;
#endif
    unsigned error = lodepng_decode(&decoded, &width, &height, &state, bytes, size);
    lodepng_state_cleanup(&state);
    auto* buf = reinterpret_cast<lv_draw_buf_t*>(decoded);
    bool ok = !error && buf && width <= 320 && height <= 240;
    if (ok) {
        image.header.magic = LV_IMAGE_HEADER_MAGIC;
        image.header.cf = LV_COLOR_FORMAT_ARGB8888;
        image.header.w = width;
        image.header.h = height;
        image.header.stride = 4 * width;
        image.data = bytes;
        image.data_size = 4 * width * height;
        for (size_t i = 0; i < image.data_size; i += 4) {
            bytes[i] = buf->data[i + 2];  // LVGL native BGRA
            bytes[i + 1] = buf->data[i + 1];
            bytes[i + 2] = buf->data[i];
            bytes[i + 3] = buf->data[i + 3];
        }
    }
    if (buf) {
        lv_draw_buf_destroy(buf);
    }
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    lv_mem_remove_pool(pool);
#endif
    return ok;
#else
    return false;
#endif
}
}  // namespace

void* DrawingOverlay::operator new(size_t bytes, const std::nothrow_t&) noexcept {
    return Allocate(bytes);
}

void DrawingOverlay::operator delete(void* ptr) noexcept { std::free(ptr); }

void DrawingOverlay::FreeBytes::operator()(uint8_t* ptr) const { std::free(ptr); }

void DrawingOverlay::RegisterTools(std::function<bool()> music_active) {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.drawing.show", "Show a drawing from the drawing service. Format: png or gif.",
        PropertyList({Property("url", kPropertyTypeString).SetMaxLength(drawing::kMaxUrlBytes),
                      Property("format", kPropertyTypeString).SetMaxLength(3),
                      Property("title", kPropertyTypeString, std::string())
                          .SetMaxLength(drawing::kMaxTitleBytes),
                      Property("duration_s", kPropertyTypeInteger, drawing::kDefaultSeconds,
                               drawing::kMinSeconds, drawing::kMaxSeconds)}),
        [this, music_active = std::move(music_active)](const PropertyList& args) -> ToolResult {
            const auto& url = args["url"].value<std::string>();
            const auto& format = args["format"].value<std::string>();
            const auto& title = args["title"].value<std::string>();
            if (!drawing::IsAllowedUrl(url, MediaPrefix()) || !drawing::ValidFormat(format) ||
                title.find_first_of("\r\n") != title.npos) {
                return std::unexpected("Invalid drawing URL, format or title");
            }
            if (music_active()) {
                return std::unexpected("Music is active");
            }
            CJsonUniquePtr result(cJSON_CreateObject());
            if (!result || !Enqueue(url, format, title, args["duration_s"].value<int>())) {
                return std::unexpected("Drawing unavailable");
            }
            cJSON_AddBoolToObject(result.get(), "ok", true);
            cJSON_AddStringToObject(result.get(), "status", "loading");
            cJSON_AddStringToObject(result.get(), "format", format.c_str());
            cJSON_AddStringToObject(result.get(), "title", title.c_str());
            return ReturnValue(result.release());
        });
    mcp.AddTool("self.drawing.clear", "Dismiss the drawing or cancel its download.", {},
                [this](const PropertyList&) -> ToolResult {
                    Clear();
                    return ReturnValue(true);
                });
    mcp.AddTool("self.drawing.get_state", "Read the current drawing state.", {},
                [this](const PropertyList&) -> ToolResult {
                    cJSON* result = cJSON_CreateObject();
                    if (!result) {
                        return std::unexpected("Drawing state unavailable");
                    }
                    std::lock_guard lock(mutex_);
                    const bool busy = state_.Active() || state_.Loading();
                    cJSON_AddBoolToObject(result, "active", state_.Active());
                    cJSON_AddBoolToObject(result, "loading", state_.Loading());
                    cJSON_AddStringToObject(result, "format", busy ? latest_.format : "");
                    cJSON_AddStringToObject(result, "title", busy ? latest_.title : "");
                    cJSON_AddNumberToObject(result, "remaining_s", state_.Remaining(NowMs()));
                    return ReturnValue(result);
                });
}

bool DrawingOverlay::Enqueue(const std::string& url, const std::string& format,
                             const std::string& title, int duration_s) {
    std::lock_guard lock(mutex_);
    if (shutting_down_ || url.size() >= sizeof(latest_.url) ||
        format.size() >= sizeof(latest_.format) || title.size() >= sizeof(latest_.title)) {
        return false;
    }
    if (!running_) {
#ifdef ESP_PLATFORM
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
        // Reuse one sleeping worker. Repeated vTaskDeleteWithCaps(nullptr) would
        // require fresh internal RAM for IDF's temporary task-deletion helper.
        auto created = xTaskCreateWithCaps(Task, "drawing", kStackBytes, this, kPriority, nullptr,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
        constexpr BaseType_t created = pdFAIL;  // Never fall back to an internal stack.
#endif
#else
        auto created = xTaskCreate(Task, "drawing", kStackBytes, this, kPriority, nullptr);
#endif
        if (created != pdPASS) {
            return false;
        }
        running_ = true;
    }
    std::memcpy(latest_.url, url.c_str(), url.size() + 1);
    std::memcpy(latest_.format, format.c_str(), format.size() + 1);
    std::memcpy(latest_.title, title.c_str(), title.size() + 1);
    latest_.duration_s = duration_s;
    latest_.generation = state_.Begin();
    pending_ = true;
    wake_.notify_one();
    return true;
}

bool DrawingOverlay::IsBusy() const {
    std::lock_guard lock(mutex_);
    return state_.Active() || state_.Loading();
}

bool DrawingOverlay::Current(uint32_t generation) const {
    std::lock_guard lock(mutex_);
    return state_.Current(generation);
}

uint32_t DrawingOverlay::VisibleGeneration() const {
    std::lock_guard lock(mutex_);
    return state_.VisibleGeneration();
}

void DrawingOverlay::DismissByTouch(uint32_t generation) {
    if (generation && generation == VisibleGeneration()) {
        Clear();
    }
}

void DrawingOverlay::Tick() {
    {
        std::lock_guard lock(mutex_);
        if (!state_.Expired(NowMs())) {
            return;
        }
    }
    Clear();
}

void DrawingOverlay::Clear() {
    {
        std::lock_guard lock(mutex_);
        state_.Clear();
        pending_ = false;
    }
    DisplayLockGuard display_lock(&lcd_);
    if (display_lock) {
        ResetViewLocked();
    }
}

void DrawingOverlay::Shutdown() {
    {
        std::unique_lock lock(mutex_);
        shutting_down_ = true;
        state_.Clear();
        wake_.notify_all();
        wake_.wait(lock, [this] { return !running_; });
    }
    Clear();
}

void DrawingOverlay::Task(void* arg) {
    static_cast<DrawingOverlay*>(arg)->Run();
#ifdef ESP_PLATFORM
    vTaskDeleteWithCaps(nullptr);
#else
    vTaskDelete(nullptr);
#endif
}

void DrawingOverlay::Run() {
    for (;;) {
        Request request;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return pending_ || shutting_down_; });
            if (shutting_down_) {
                running_ = false;
                wake_.notify_all();
                return;
            }
            request = latest_;
            pending_ = false;
        }
        // Never wait for LVGL or the network in the MCP show callback. Discard
        // the old view before allocating the next image, even on replacement.
        {
            DisplayLockGuard display_lock(&lcd_);
            if (display_lock) {
                ResetViewLocked();
            }
        }
        size_t size = 0;
        auto data = Download(request, size);
        if (!Current(request.generation)) {
            continue;
        }
        DisplayLockGuard display_lock(&lcd_);
        bool ok = display_lock && data && Current(request.generation) &&
                  RenderLocked(request, std::move(data), size);
        bool accepted;
        {
            std::lock_guard lock(mutex_);
            accepted = state_.Finish(request.generation, ok, NowMs(), request.duration_s);
        }
        if (display_lock && (!ok || !accepted)) {
            ResetViewLocked();
        }
        if (accepted && !ok) {
            ESP_LOGW(kTag, "Drawing download or decode rejected");
        }
    }
}

DrawingOverlay::Bytes DrawingOverlay::Download(const Request& request, size_t& size) {
    const int64_t deadline = NowMs() + kTotalTimeoutMs;
    auto* network = Board::GetInstance().GetNetwork();
    if (!network || !Current(request.generation)) {
        return {};
    }
    auto http = network->CreateHttp(0);
    if (!http) {
        return {};
    }
    http->SetTimeout(kReadTimeoutMs);
    http->SetKeepAlive(false);
    if (!http->Open("GET", request.url) || http->GetStatusCode() != 200 ||
        !Current(request.generation)) {
        return {};
    }
    const size_t length = http->GetBodyLength();
    const size_t capacity = drawing::BodyCapacity(length);
    if (!capacity) {
        return {};
    }
    size_t allocation = capacity;
    if (std::strcmp(request.format, "png") == 0) {
        allocation = std::max<size_t>(capacity, 320 * 240 * 4);
    }
    Bytes data(static_cast<uint8_t*>(Allocate(allocation)));
    if (!data) {
        return {};
    }
    size = drawing::ReadBody({data.get(), capacity}, length, [&](char* dest, size_t n) {
        if (!Current(request.generation) || NowMs() >= deadline) {
            return -1;
        }
        return http->Read(dest, n).value_or(-1);
    });
    if (!drawing::ValidImageHeader({data.get(), size}, request.format)) {
        return {};
    }
    return data;
}

bool DrawingOverlay::RenderLocked(const Request& request, Bytes data, size_t size) {
    if (!lcd_.IsSetupUICalled()) {
        return false;
    }
    const bool png = std::strcmp(request.format, "png") == 0;
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    // Leave space for LVGL widgets, the LZW dictionary and timer. The bundled
    // decoder may try ARGB + an index plane *before* we reject non-opaque GIFs.
    lv_mem_monitor_t memory{};
    lv_mem_monitor(&memory);
    const size_t gif_pixels =
        png ? 0 : drawing::GifDimension(data.get() + 6) * drawing::GifDimension(data.get() + 8);
    if (memory.free_biggest_size < 5 * gif_pixels + 48 * 1024) {
        return false;
    }
#endif
    bytes_ = std::move(data);
    const lv_image_dsc_t* src = nullptr;
    if (png) {
        if (!DecodePngLocked(bytes_.get(), size, png_source_)) {
            return false;
        }
        src = &png_source_;
    } else {
        lv_image_dsc_t encoded{};
        encoded.data = bytes_.get();
        encoded.data_size = size;
        gif_.emplace(&encoded);
        if (!gif_->IsLoaded() || gif_->image_dsc()->header.cf != LV_COLOR_FORMAT_RGB565) {
            return false;
        }
        gif_->SetLoopCount(0);
        gif_->SetMinFrameDelayMs(std::max<uint32_t>(80, gif_->GetMinFrameDelayMs()));
        src = gif_->image_dsc();
    }

    root_ = lv_obj_create(lv_layer_top());
    if (!root_) {
        return false;
    }
    lv_obj_remove_style_all(root_);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(root_, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(root_, lv_color_hex(0xfff7ec), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    auto* image = lv_image_create(root_);
    if (!image) {
        return false;
    }
    lv_image_set_src(image, src);
    lv_obj_center(image);
    if (gif_) {
        gif_->SetFrameCallback([image] { lv_obj_invalidate(image); });
        gif_->Start();
        if (!gif_->IsPlaying()) {
            return false;
        }
    }
    if (*request.title) {
        auto* label = lv_label_create(root_);
        if (!label) {
            return false;
        }
        if (auto* theme = lcd_.GetTheme()) {
            if (auto font = theme->GetTextFont()) {
                lv_obj_set_style_text_font(label, font->font(), 0);
            }
        }
        lv_obj_set_style_text_color(label, lv_color_hex(0xfff7ec), 0);
        lv_obj_set_style_bg_color(label, lv_color_hex(0x432e30), 0);
        lv_obj_set_style_bg_opa(label, LV_OPA_70, 0);
        lv_obj_set_style_radius(label, 14, 0);
        lv_obj_set_style_pad_hor(label, 14, 0);
        lv_obj_set_style_pad_ver(label, 3, 0);
        lv_obj_set_style_max_width(label, lcd_.width() - 24, 0);
        const auto* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
        lv_obj_set_height(label, lv_font_get_line_height(font) + 6);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_label_set_text(label, request.title);
        lv_obj_align(label, LV_ALIGN_BOTTOM_MID, 0, -5);
    }
    return true;
}

void DrawingOverlay::ResetViewLocked() {
    if (gif_) {
        gif_->Stop();
        gif_->SetFrameCallback({});
    }
    if (root_) {
        lv_obj_delete(root_);  // Includes the image widget still referencing the descriptor.
        root_ = nullptr;
    }
    if (gif_ && gif_->IsLoaded()) {
        lv_image_cache_drop(gif_->image_dsc());
    }
    if (png_source_.data) {
        lv_image_cache_drop(&png_source_);
        png_source_ = {};
    }
    gif_.reset();  // Destroy the LVGL timer and decoder before its input.
    bytes_.reset();
}
