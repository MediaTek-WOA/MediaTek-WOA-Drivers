/* SPDX-License-Identifier: MIT
 * Creates the Gallium Panfrost pipe_screen backed by the native WDDM KMT
 * transport for yunluo Mali-G57 MC2 (Valhall v9).
 */
#include "pipe/p_screen.h"
#include "util/driconf.h"
#include "util/macros.h"
#include "pan_public.h"
#include <windows.h>

extern int __cdecl mali_drm_open_wddm(void);

static const driOptionDescription d3d10_panfrost_options[] = {
#include "driinfo_panfrost.h"
};

struct pipe_screen *
d3d10_create_screen(void)
{
   int fd = mali_drm_open_wddm();
   if (fd < 0)
      return NULL;

   driOptionCache info = {0};
   driOptionCache values = {0};
   struct pipe_screen_config config = {
      .options = &values,
      .options_info = &info,
   };
   driParseOptionInfo(&info, d3d10_panfrost_options, ARRAY_SIZE(d3d10_panfrost_options));
   struct pipe_screen *screen = panfrost_create_screen(fd, &config, NULL);
   driDestroyOptionCache(&values);
   driDestroyOptionInfo(&info);
   return screen;
}
