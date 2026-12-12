/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool applied;
    unsigned removed, softened;
} muse_avatar_matte_stats_t;

/* Conservative, opt-in uniform-white matting. Never a global white color key.
 * RGB565 is immutable while the A8 mask is computed. Work is bounded to 466x466.
 * Callers own an N-byte mask and a queue of N packed 24-bit pixel indices
 * (3N bytes), normally in PSRAM. Ian: the upstream N-entry uint32 queue is
 * 868 KB at 466x466 and no longer fits beside the still within the avatar
 * allocator's 1 MB PSRAM reserve on the s3-216, so the matte silently stayed
 * pending and the white background showed. 466*466 < 2^24, so 3 bytes an
 * index is lossless and saves 217 KB.
 * Rejected/blank backgrounds produce an all-opaque mask. No allocation or I/O. */
bool muse_avatar_white_candidate(const uint16_t *pixels,int width,int height);
bool muse_avatar_white_mask(const uint16_t *pixels,int width,int height,
                            uint8_t *alpha,uint8_t *queue,size_t queue_entries,
                            muse_avatar_matte_stats_t *stats);
/* Remove white edge contamination after the complete mask is known. RGB stays
 * unpremultiplied; the renderer composites it with A8 over its actual canvas. */
void muse_avatar_matte_decontaminate(uint16_t *pixels,const uint8_t *alpha,size_t count);
