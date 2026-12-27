/* QATENtion AST2400 lab encoder. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ASPEED_AST2400_VIDEO_H
#define ASPEED_AST2400_VIDEO_H

#define VE_WIDTH 640
#define VE_HEIGHT 480
#define VE_RGB_SIZE (VE_WIDTH * VE_HEIGHT * 3)
#define VE_MAX_STREAM (1024 * 1024)

size_t ast2400_encode_frame(const uint8_t *pixels, uint8_t *out,
                            unsigned quality, bool yuv420);
#endif
