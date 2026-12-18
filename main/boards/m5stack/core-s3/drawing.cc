// IDF discovers only board-local sources via BOARD_SOURCES. The Linux simulator
// compiles this shared implementation directly, without any CoreS3 drivers.
#include "drawing/drawing_overlay.cc"
