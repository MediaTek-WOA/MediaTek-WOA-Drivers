#include "scanout.h"
#ifndef _KERNEL_MODE
#include <string.h>
#endif

int YgLayout(YG_SCREEN *s, unsigned long long physical, unsigned width,
             unsigned height, unsigned pitch)
{
    if (!((width == 1200 && height == 2000) || (width == 2000 && height == 1200)) ||
        pitch < width * 4 || pitch > YG_MAX_PITCH || (pitch & 3) ||
        physical < YG_BASE || physical >= YG_END || (physical & 3) ||
        (unsigned long long)pitch * height > YG_END - physical)
        return 0;
    *s = (YG_SCREEN){ width, height, pitch, (size_t)pitch * height, NULL, NULL };
    return 1;
}

static int validRect(const YG_SCREEN *s, YG_RECT r)
{
    return r.left >= 0 && r.top >= 0 && r.left < r.right && r.top < r.bottom &&
           (unsigned)r.right <= s->width && (unsigned)r.bottom <= s->height;
}

static int validSource(const void *src, unsigned pitch, unsigned w, unsigned h)
{
    return src && pitch >= w * 4 && pitch <= YG_MAX_PITCH && !(pitch & 3) &&
           (size_t)src <= (size_t)-1 - (size_t)pitch * h;
}

/* The DOD primary is the completed image, including the destinations of moves.
 * Reading those destinations avoids WC reads and overlapping scroll hazards.
 * All offsets below are bounded by the validated pitches and panel height. */
static int copyRect(YG_SCREEN *s, const YG_FRAME *f, YG_RECT r, int visible)
{
    if (!validRect(s, r)) return 0;
    size_t n = (size_t)(r.right - r.left) * 4;
    for (int y = r.top; y < r.bottom; ++y) {
        size_t offset = (size_t)y * s->pitch + r.left * 4;
        memcpy(s->shadow + offset, f->pixels + (size_t)y * f->pitch + r.left * 4, n);
        if (visible) memcpy(s->front + offset, s->shadow + offset, n);
    }
    return 1;
}

int YgPresent(YG_SCREEN *s, const YG_FRAME *f, int refresh, int visible)
{
    if (!s->front || !s->shadow || f->bpp != 4 || f->pitch <= 0 ||
        !validSource(f->pixels, (unsigned)f->pitch, s->width, s->height) ||
        (f->moveCount && !f->moves) || (f->dirtyCount && !f->dirty) ||
        f->dirtyCount > 65536 || f->moveCount > 65536)
        return 0;

    /* Validate the whole batch before writing. Bound worst-case work from
     * repeated overlapping rectangles by falling back to a full refresh. */
    size_t area = 0;
    for (unsigned i = 0; i < f->moveCount; ++i) {
        YG_MOVE m = f->moves[i];
        YG_RECT r = m.DestRect;
        if (!validRect(s, r) || m.SourcePoint.x < 0 || m.SourcePoint.y < 0 ||
            (unsigned)m.SourcePoint.x > s->width - (r.right - r.left) ||
            (unsigned)m.SourcePoint.y > s->height - (r.bottom - r.top)) return 0;
        area += (size_t)(r.right - r.left) * (r.bottom - r.top);
    }
    for (unsigned i = 0; i < f->dirtyCount; ++i) {
        YG_RECT r = f->dirty[i];
        if (!validRect(s, r)) return 0;
        area += (size_t)(r.right - r.left) * (r.bottom - r.top);
    }
    if (refresh || area >= (size_t)s->width * s->height || !area) {
        YG_RECT full = { 0, 0, (int)s->width, (int)s->height };
        return copyRect(s, f, full, visible);
    }
    for (unsigned i = 0; i < f->moveCount; ++i)
        if (!copyRect(s, f, f->moves[i].DestRect, visible)) return 0;
    for (unsigned i = 0; i < f->dirtyCount; ++i)
        if (!copyRect(s, f, f->dirty[i], visible)) return 0;
    return 1;
}

void YgShow(YG_SCREEN *s, int visible)
{
    for (unsigned y = 0; y < s->height; ++y) {
        size_t row = (size_t)y * s->pitch;
        if (visible) memcpy(s->front + row, s->shadow + row, s->width * 4);
        else memset(s->front + row, 0, s->width * 4);
    }
}

/* Crash/boot console: no locks, allocation, or access to the pageable shadow. */
int YgSystemWrite(YG_SCREEN *s, const unsigned char *src, unsigned w, unsigned h,
                  unsigned pitch, unsigned x, unsigned y)
{
    if (!s->front || !w || !h || x >= s->width || y >= s->height ||
        w > s->width - x || h > s->height - y || !validSource(src, pitch, w, h))
        return 0;
    for (unsigned i = 0; i < h; ++i)
        memcpy(s->front + (size_t)(y + i) * s->pitch + x * 4,
               src + (size_t)i * pitch, w * 4);
    return 1;
}
