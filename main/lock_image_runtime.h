#pragma once

#include <cstdint>

// notas-voz: custom lock-screen pictures from the SD card.
//
// The lock screen's clock stops while the panel sleeps, so it shows a picture instead when
// the SD card has one. Pictures are BMP files (1, 4, 8, 16, 24 or 32 bits per pixel), looked
// up in this order:
//   1. bloqueo/*.bmp     FolloUp's own folder; one is picked at random on every lock.
//   2. sleep.bmp         CrossPoint's single custom sleep image.
//   3. .sleep/*.bmp, then sleep/*.bmp   CrossPoint's sleep image folders.
// A landscape picture is turned to portrait, and every picture is scaled to fit the
// 480 x 800 screen (no cropping, white margins) and dithered to black and white.
// 480 x 800 portrait BMPs look best.
namespace lock_image_runtime {

constexpr int kWidth = 480;
constexpr int kHeight = 800;
constexpr int kStrideBytes = kWidth / 8;

// Picks the next picture and decodes it. Returns a kWidth x kHeight 1-bit bitmap
// (row-major, MSB first, a set bit is black) that stays valid until the next call, or
// nullptr when there is no usable picture (no SD, USB storage mode, no BMP, bad file).
// Blocks while it reads the SD card, typically well under a second.
const uint8_t* PrepareNext();

}  // namespace lock_image_runtime
