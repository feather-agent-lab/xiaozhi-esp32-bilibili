# CoreS3 drawing overlay

`LcdDisplay` owns the overlay. CoreS3 builds it through the board source glob;
the Linux simulator compiles `drawing_overlay.cc` directly. Other boards do not
register the tools.

| Device MCP tool | Arguments | Successful result (JSON in MCP text content) |
| --- | --- | --- |
| `self.drawing.show` | `url`, `format` (`png` or `gif`), optional `title` (one line, ≤96 UTF-8 bytes), optional `duration_s` (integer 10–300, default 90) | `{"ok":true,"status":"loading","format":"png","title":"粉色恐龙"}` |
| `self.drawing.get_state` | none | `{"active":true,"loading":false,"format":"png","title":"粉色恐龙","remaining_s":89}` |
| `self.drawing.clear` | none | `true` (also cancels a pending load) |

- Use a direct 200 response under `CONFIG_CORES3_DRAWING_URL_PREFIX` (default
  `https://www.ftrtec.top/drawing-media/v1/art/`). Use URL-safe ASCII IDs, not
  encoded paths, fragments or redirects; query signatures are supported. The
  complete URL is limited to 1024 bytes. Linux tests can override the prefix
  with `XIAOZHI_SIM_DRAWING_URL_PREFIX=http://127.0.0.1:`. Leave it unset in use.
- Send at most 512 KiB, native size up to 320×240. PNG supports up to 8 bits
  per channel. Use opaque GIF87a/89a with a global palette and a full-canvas
  first frame (the RGB565 fast path). The overlay centers, not stretches, images.
- `loading` means accepted, **not** rendered. A newer request invalidates the
  previous generation. A download/decode failure leaves the state empty.
  `remaining_s` starts when rendering succeeds; expiry runs on the app clock.
  Starting music dismisses/cancels art. A show request during music fails.
- In `music_interrupt_only`, hold one finger inside the guarded area for at
  least 120 ms to close the same visible image without touching the voice path.

## Memory and concurrency

One priority-2 task is created lazily, with a reusable 16 KiB PSRAM stack on
ESP-IDF. External task stacks must be enabled. Only the latest request is queued.
Compressed bytes and PNG output share one allocation (≤512 KiB) with no internal
RAM fallback. The private CoreS3 build uses a 1 MiB LVGL pool in PSRAM. LodePNG
gets another temporary 1 MiB PSRAM pool under the display lock; the decoder and
its output are destroyed before removing the pool. GIF decoder memory uses the
existing LVGL pool. The 512 KiB limit is on the payload, not total decode memory.
FreeRTOS control structures, MCP and the network stack retain their normal costs.

The application task serializes show/clear, music, expiry and touch actions. The
worker checks the generation before and after drawing. No HTTP I/O holds either
lock. Delete widgets, evict descriptors and destroy the GIF timer+decoder under
`DisplayLockGuard` before releasing backing bytes. Cancellation during a blocking
HTTP read discards the detached request's private bytes when that read returns.

Run `python -m unittest discover -s scripts/tests -v` in the IDF 6.1 environment.
The simulator repository also exercises the real MCP, LVGL and browser paths.
