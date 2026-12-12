/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <stdio.h>
#include <string.h>
#include "gpud_hud.h"
static void expire(struct gpud_hud_meter *meter, uint64_t now)
{
    while (meter->count && now >= meter->times[meter->first] &&
        now - meter->times[meter->first] >= 1000000000ULL) {
        meter->first = (meter->first + 1) % GPUD_HUD_SAMPLES;
        meter->count--;
    }
}
void gpud_hud_record(struct gpud_hud_meter *meter, uint64_t now, unsigned int direct)
{
    expire(meter, now);
    if (meter->count == GPUD_HUD_SAMPLES) {
        meter->first = (meter->first + 1) % GPUD_HUD_SAMPLES;
        meter->count--;
    }
    meter->times[(meter->first + meter->count++) % GPUD_HUD_SAMPLES] = now;
    meter->direct = direct != 0;
}
void gpud_hud_text(struct gpud_hud_meter *meter, uint64_t now, char *text, unsigned int size)
{
    expire(meter, now);
    snprintf(text, size, "%u FPS%s", meter->count, meter->direct ? " S" : "");
}
static const uint8_t digits[10][7] = {
    {14,17,17,17,17,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
    {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
    {14,17,17,15,1,1,14}
};
static const uint8_t letters[3][7] = {
    {31,16,16,30,16,16,16}, {30,17,17,30,16,16,16}, {15,16,16,14,1,1,30}
};
int gpud_hud_draw(uint32_t *pixels, unsigned int width, unsigned int height, unsigned int pitch, const char *text)
{
    if (!pixels || !text || width != GPUD_HUD_WIDTH || height != GPUD_HUD_HEIGHT || pitch < width * 4 || pitch % 4)
        return -1;
    for (unsigned int y = 0; y < height; y++) {
        uint32_t *row = (void *)((unsigned char *)pixels + (size_t)y * pitch);
        for (unsigned int x = 0; x < width; x++)
            row[x] = x < 2 || y < 2 || x >= width - 2 || y >= height - 2 ? 0 : 0xb00b1116U;
    }
    for (unsigned int i = 0; text[i] && i < 14; i++) {
        const uint8_t *glyph = NULL;
        char c = text[i];
        if (c >= '0' && c <= '9') glyph = digits[c - '0'];
        else if (c == 'F') glyph = letters[0];
        else if (c == 'P') glyph = letters[1];
        else if (c == 'S') glyph = letters[2];
        if (!glyph) continue;
        unsigned int left = c == 'S' && i && text[i-1] == ' ' && i > 4 ? 82 : 5 + i * 6;
        for (unsigned int y = 0; y < 7; y++) {
            uint32_t *row = (void *)((unsigned char *)pixels + (size_t)(y + 6) * pitch);
            for (unsigned int x = 0; x < 5; x++) if (glyph[y] & (1U << (4 - x)))
                row[left + x] = left == 82 ? 0xff80ff80U : 0xffffffffU;
        }
    }
    return 0;
}
