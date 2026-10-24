#pragma once

// Wire protocol between the Pi's console mirror (terminal-host/eink_term.py)
// and this machine, over the USB serial link (the S3's USB-Serial-JTAG CDC,
// /dev/ttyACM0 on the Pi). The Linux console does all terminal emulation;
// this side only paints the character grid it is sent.
//
// Every frame, both directions:
//
//   0xA5 0x5A  type:u8  len:u16le  payload[len]  sum:u8
//
// sum is the low byte of type + both len bytes + every payload byte. A bad
// sum or an unknown type drops the frame and the parser hunts for the next
// 0xA5 0x5A, so a link opened mid-frame recovers on its own.
//
// Pi -> PaperS3
//   SIZE    rows:u8 cols:u8          the console geometry; clears the grid
//   ROW     row:u8 then cols cells   one cell = codepoint:u16le attr:u8
//                                    attr is the VGA byte from /dev/vcsa:
//                                    fg = bits 0-3, bg = bits 4-6
//   CURSOR  row:u8 col:u8
//   FLUSH   (empty)                  end of a batch: the screen may refresh
//
// PaperS3 -> Pi
//   HELLO   rows:u8 cols:u8 version:u8   sent at boot and every 2 s until a
//                                        SIZE arrives; the Pi answers with
//                                        SIZE and the whole screen

#include <cstdint>

namespace term_proto {

constexpr uint8_t SYNC0 = 0xA5;
constexpr uint8_t SYNC1 = 0x5A;
constexpr uint8_t VERSION = 1;

enum Type : uint8_t {
  SIZE = 0x01,
  ROW = 0x02,
  CURSOR = 0x03,
  FLUSH = 0x04,
  HELLO = 0x81,
};

constexpr int CELL_BYTES = 3;
constexpr int MAX_PAYLOAD = 2 + 255 * CELL_BYTES;

}  // namespace term_proto
