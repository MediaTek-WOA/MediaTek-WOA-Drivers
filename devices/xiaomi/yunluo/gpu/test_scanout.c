#include "scanout.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void layouts(void)
{
    YG_SCREEN s;
    assert(YgLayout(&s, YG_BASE, 1200, 2000, 4800) && s.bytes == 9600000);
    assert(YgLayout(&s, YG_END - 9600000, 2000, 1200, 8000));
    assert(!YgLayout(&s, YG_END - 9599996, 2000, 1200, 8000));
    assert(!YgLayout(&s, 0x13000000, 1200, 2000, 4800));
    assert(!YgLayout(&s, ULLONG_MAX - 7, 1200, 2000, 4800));
    assert(!YgLayout(&s, YG_BASE + 1, 1200, 2000, 4800));
    assert(!YgLayout(&s, YG_BASE, 1200, 2000, 4796));
    assert(!YgLayout(&s, YG_BASE, 1200, 2000, 4802));
    assert(!YgLayout(&s, YG_BASE, 1200, 2000, UINT_MAX));
    assert(!YgLayout(&s, YG_BASE, UINT_MAX, UINT_MAX, 4800));
    assert(!YgLayout(&s, YG_BASE, 1920, 1080, 7680));
    assert(!YgLayout(&s, YG_BASE, 1200, 2000, 65536));
}

static void panel(unsigned w, unsigned h)
{
    YG_SCREEN s;
    const unsigned srcPitch = w * 4 + 12;
    assert(YgLayout(&s, YG_BASE, w, h, w * 4 + 32));
    unsigned char *src = malloc(h * srcPitch);
    unsigned char *front = malloc(s.bytes + 32);
    s.shadow = calloc(1, s.bytes);
    assert(src && front && s.shadow);
    s.front = front + 16;
    memset(front, 0xac, s.bytes + 32);
    for (size_t i = 0; i < srcPitch * h; ++i) src[i] = (unsigned char)(i * 71 + 39);
    YG_FRAME f = {src, (int)srcPitch, 4, 0, 0, NULL, NULL};
    assert(YgPresent(&s, &f, 0, 1));
    for (unsigned i = 0; i < h; ++i)
        assert(!memcmp(s.front + s.pitch * i, src + srcPitch * i, w * 4));

    unsigned char initial = s.front[0];
    memset(src, 0xc5, h * srcPitch);
    YG_RECT dirty[] = {{(int)w - 1, (int)h - 1, (int)w, (int)h}, {5, 4, 8, 6}};
    YG_MOVE move = {{2, 2}, {2, 3, 5, 6}};
    f.dirty = dirty; f.dirtyCount = 2;
    f.moves = &move; f.moveCount = 1;
    assert(YgPresent(&s, &f, 0, 1));
    assert(s.front[0] == initial && s.front[s.pitch * 3 + 8] == 0xc5);
    assert(s.front[s.pitch * 4 + 7 * 4] == 0xc5);
    assert(s.front[(h - 1) * s.pitch + w * 4 - 1] == 0xc5);
    assert(s.front[s.pitch * 6 + 8] != 0xc5);

    /* Invalid later entries may not cause earlier moves to be drawn. */
    memset(src, 0x1a, h * srcPitch);
    const YG_RECT bad[] = {{INT_MIN, 0, 9, 10}, {1, -1, 3, 4}, {2, 1, 2, 8},
                           {3, 4, 1, 2}, {0, 0, INT_MAX, 1}, {0, 0, 1, INT_MAX}};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        dirty[1] = bad[i];
        assert(!YgPresent(&s, &f, 1, 1));
        assert(s.front[s.pitch * 3 + 8] == 0xc5 && s.shadow[s.pitch * 3 + 8] == 0xc5);
    }
    f.dirtyCount = 1;
    move.SourcePoint.x = INT_MAX;
    assert(!YgPresent(&s, &f, 0, 1));
    move.SourcePoint.x = 0; move.SourcePoint.y = -1;
    assert(!YgPresent(&s, &f, 0, 1));
    f.moves = NULL;
    assert(!YgPresent(&s, &f, 0, 1));
    f.moveCount = 0; f.dirtyCount = UINT_MAX;
    assert(!YgPresent(&s, &f, 0, 1));
    f.dirtyCount = 1; f.dirty = NULL;
    assert(!YgPresent(&s, &f, 0, 1));
    f.dirty = dirty; f.bpp = 3;
    assert(!YgPresent(&s, &f, 0, 1));
    f.bpp = 4;
    int pitches[] = {INT_MIN, -1, 0, (int)w * 4 - 4, (int)w * 4 + 2, INT_MAX};
    for (size_t i = 0; i < sizeof(pitches) / sizeof(*pitches); ++i) {
        f.pitch = pitches[i];
        assert(!YgPresent(&s, &f, 0, 1));
    }
    f.pitch = (int)srcPitch; f.pixels = NULL;
    assert(!YgPresent(&s, &f, 0, 1));
    f.pixels = src;
    YgShow(&s, 0);
    assert(!s.front[0] && !s.front[s.pitch * 3 + 8]);
    assert(YgPresent(&s, &f, 0, 0));
    assert(!s.front[(h - 1) * s.pitch + w * 4 - 1]);
    YgShow(&s, 1);
    assert(s.front[0] == initial && s.front[(h - 1) * s.pitch + w * 4 - 1] == 0x1a);
    assert(YgPresent(&s, &f, 1, 1) && s.front[0] == 0x1a);

    free(s.shadow); s.shadow = NULL;
    unsigned char console[20] = {1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0, 9, 10, 11, 12, 13, 14, 15, 16};
    assert(YgSystemWrite(&s, console, 2, 2, 12, w - 2, h - 2));
    assert(s.front[(h - 1) * s.pitch + w * 4 - 1] == 16);
    assert(!YgSystemWrite(&s, console, 2, 2, 12, w - 1, h - 2));
    assert(!YgSystemWrite(&s, console, 2, 2, 4, 0, 0));
    assert(!YgSystemWrite(&s, console, UINT_MAX, 1, 8, 0, 0));
    assert(!YgSystemWrite(&s, console, 1, 1, 8, UINT_MAX, UINT_MAX));
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = w * 4; x < s.pitch; ++x) assert(s.front[y * s.pitch + x] == 0xac);
    for (unsigned i = 0; i < 16; ++i)
        assert(front[i] == 0xac && front[s.bytes + 16 + i] == 0xac);
    free(front); free(src);
    s.front = NULL;
    assert(!YgSystemWrite(&s, console, 2, 2, 12, 0, 0));
    assert(!YgPresent(&s, &f, 0, 1));
}

int main(void)
{
    layouts();
    panel(1200, 2000);
    panel(2000, 1200);
    puts("PASS: yunluo native layouts, pitch/format, damage, moves, blank/repaint, system display, bounds");
    return 0;
}
