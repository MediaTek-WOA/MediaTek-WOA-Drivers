#pragma once
#ifdef _KERNEL_MODE
#include <ntddk.h>
#include <dispmprt.h>
typedef RECT YG_RECT;
typedef D3DKMT_MOVE_RECT YG_MOVE;
#else
#include <stddef.h>
typedef struct { int left, top, right, bottom; } YG_RECT;
typedef struct { struct { int x, y; } SourcePoint; YG_RECT DestRect; } YG_MOVE;
#endif

/* MemoryMapLib's Display Reserved is a bound, never a fallback mapping. */
#define YG_BASE 0xfe2c3000ULL
#define YG_END  (YG_BASE + 0x01d3c000ULL)
#define YG_MAX_PITCH 65536u

typedef struct {
    unsigned width, height, pitch;
    size_t bytes;
    unsigned char *front, *shadow;
} YG_SCREEN;

typedef struct {
    const unsigned char *pixels;
    int pitch;
    unsigned bpp, moveCount, dirtyCount;
    const YG_MOVE *moves;
    const YG_RECT *dirty;
} YG_FRAME;

int YgLayout(YG_SCREEN *screen, unsigned long long physical, unsigned width,
             unsigned height, unsigned pitch);
int YgPresent(YG_SCREEN *screen, const YG_FRAME *frame, int refresh, int visible);
void YgShow(YG_SCREEN *screen, int visible);
int YgSystemWrite(YG_SCREEN *screen, const unsigned char *src, unsigned width,
                  unsigned height, unsigned pitch, unsigned x, unsigned y);
