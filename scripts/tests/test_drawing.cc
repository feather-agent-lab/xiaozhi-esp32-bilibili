#include "boards/m5stack/core-s3/touch_guard.h"
#include "drawing/drawing_policy.h"
#include "idle_emotion_policy.h"

#include <array>
#include <cassert>
#include <string>
#include <vector>

using namespace drawing;

static void TestUrls() {
    const std::string dir = "https://www.ftrtec.top/drawing-media/v1/art/";
    assert(IsAllowedUrl(dir + "id-1.png?sig=a%2Fb", dir));
    assert(IsAllowedUrl(dir + std::string(kMaxUrlBytes - dir.size(), 'x'), dir));
    assert(!IsAllowedUrl(dir + std::string(kMaxUrlBytes - dir.size() + 1, 'x'), dir));
    for (auto suffix : {"", "../x", "./x", "a/../x", "%2e%2E/x", "a%2fb", "//x", "x#x", "x\\y",
                        "foo\r\nfoo", "a b"}) {
        assert(!IsAllowedUrl(dir + suffix, dir));
    }
    assert(!IsAllowedUrl("http://www.ftrtec.top/drawing-media/v1/art/x", dir));
    assert(!IsAllowedUrl("https://www.ftrtec.top.other/drawing-media/v1/art/x", dir));
    assert(!IsAllowedUrl("https://www.ftrtec.top@other/drawing-media/v1/art/x", dir));
    assert(!IsAllowedUrl("https://www.ftrtec.top/drawing-media/v1/artifact/x", dir));
    assert(!IsAllowedUrl(dir + "id", ""));
    const std::string test = "http://127.0.0.1:";
    assert(IsAllowedUrl(test + "80/art", test));
    assert(IsAllowedUrl(test + "80/art", test + "80"));
    assert(!IsAllowedUrl(test + "8080/art", test + "80"));
    assert(!IsAllowedUrl(test + "80/art", test + "80/other/"));
    assert(!IsAllowedUrl(test + "80/art", dir));
    for (auto port : {"", "0", "65536", "12x", "80@somehost"}) {
        assert(!IsAllowedUrl(test + port + "/x", test));
    }
}

static void TestMedia() {
    assert(ValidFormat("png") && ValidFormat("gif"));
    assert(!ValidFormat("PNG") && !ValidFormat("jpeg"));
    std::array<uint8_t, 45> png{};
    std::memcpy(png.data(), "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);
    png[18] = 1;
    png[19] = 64;
    png[23] = 240;
    png[24] = 8;
    std::memcpy(png.data() + 37, "IEND", 4);
    assert(ValidImageHeader(png, "png") && !HasMagic(png, "gif"));
    assert(!HasMagic(std::span(png).first(7), "png"));
    png[19]++;
    assert(!ValidImageHeader(png, "png"));
    png[19]--;
    png[24] = 16;
    assert(!ValidImageHeader(png, "png"));
    png[7] = '\r';
    assert(!HasMagic(png, "png"));
    std::array<uint8_t, 21> gif{'G', 'I', 'F', '8', '9', 'a', 240, 0, 180, 0, 0x80};
    gif.back() = ';';
    assert(ValidImageHeader(gif, "gif") && !HasMagic(gif, "png"));
    gif[4] = '7';
    assert(ValidImageHeader(gif, "gif"));
    gif[4] = '8';
    assert(!HasMagic(gif, "gif"));
}

static void TestStreaming() {
    auto transfer = [](size_t declared, size_t actual) {
        std::vector<uint8_t> storage(BodyCapacity(declared) + 1, 0xff);
        size_t n = ReadBody(std::span(storage).first(storage.size() - 1), declared,
                            [&](char* p, size_t count) {
                                auto chunk = std::min<size_t>({count, actual, 137});
                                std::memset(p, 0x55, chunk);
                                actual -= chunk;
                                return static_cast<int>(chunk);
                            });
        assert(storage.back() == 0xff);
        return n;
    };
    static_assert(kMaxBytes == 512 * 1024);
    assert(BodyCapacity(kMaxBytes + 1) == 0);
    assert(transfer(kMaxBytes, kMaxBytes) == kMaxBytes);
    assert(transfer(0, kMaxBytes) == kMaxBytes);
    assert(transfer(0, kMaxBytes + 1) == 0);
    assert(transfer(10, 11) == 0 && transfer(10, 9) == 0);
    assert(transfer(0, 17) == 17);
    std::array<uint8_t, 4> buf{};
    assert(ReadBody(buf, 4, [](char*, size_t) { return -1; }) == 0);
}

static void TestLifecycleAndIdle() {
    Lifecycle state;
    auto old = state.Begin();
    auto fresh = state.Begin();
    assert(!state.Finish(old, true, 100, 10));
    assert(state.Loading() && !state.Active() && !state.VisibleGeneration());
    assert(state.Finish(fresh, true, 25000, kDefaultSeconds));
    assert(state.VisibleGeneration() == fresh && !state.Loading());
    assert(state.Remaining(25000) == 90 && state.Remaining(114999) == 1);
    assert(!state.Expired(114999) && state.Expired(115000));
    assert(state.Remaining(115000) == 0);
    old = state.Begin();
    state.Clear();
    assert(!state.Finish(old, true, 0, 10) && !state.Active() && !state.Loading());
    fresh = state.Begin();
    assert(state.Finish(fresh, false, 500, 60) && !state.Active() && !state.Loading());

    IdleEmotionPolicy policy;
    for (int t = 0; t <= 300000; t += 1000) {
        assert(std::string_view(policy.Evaluate(t, false, false, false, true)) == "neutral");
        assert(!policy.ShouldAllowPowerSaveSleepEmotion(t, false, false, false, true));
    }
    assert(std::string_view(policy.Evaluate(300001, true, false, false, true)) == "music");
    assert(std::string_view(policy.Evaluate(300002, false, false, false, false)) == "neutral");
    assert(std::string_view(policy.Evaluate(301002, false, false, true, false)) == "neutral");
}

static void TestTouch() {
    CoreS3TouchGuard guard;
    auto poll = [&](int ms, int x, int y, int fingers, bool music, uint32_t generation) {
        return guard.Update(fingers, x, y, ms, false, music, generation);
    };
    constexpr auto none = TouchAction::kNone;
    assert(poll(0, 20, 18, 1, false, 7) == none);
    assert(poll(119, 20, 18, 1, false, 7) == none);
    assert(poll(120, 20, 18, 1, false, 7) == TouchAction::kDismissDrawing);
    assert(poll(300, 20, 18, 1, false, 7) == none);
    for (auto [x, y, n] :
         {std::array{19, 120, 1}, {300, 120, 1}, {160, 17, 1}, {160, 222, 1}, {160, 120, 2}}) {
        guard.Reset();
        assert(poll(0, x, y, n, false, 7) == none);
        assert(poll(150, 160, 120, 1, false, 7) == none);
    }
    guard.Reset();
    assert(poll(0, 160, 120, 1, false, 7) == none);
    assert(poll(150, 160, 120, 1, false, 8) == none);
    guard.Reset();
    assert(poll(0, 160, 120, 1, false, 7) == none);
    assert(poll(150, 160, 120, 1, true, 0) == none);
    guard.Reset();
    assert(poll(0, 160, 120, 1, true, 7) == none);
    assert(poll(150, 160, 120, 1, true, 7) == TouchAction::kInterruptMusic);
}

int main() {
    TestUrls();
    TestMedia();
    TestStreaming();
    TestLifecycleAndIdle();
    TestTouch();
}
