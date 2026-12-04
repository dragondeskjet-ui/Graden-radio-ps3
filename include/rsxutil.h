#ifndef __RSXUTIL_H__
#define __RSXUTIL_H__

#include <ppu-types.h>
#include <rsx/rsx.h>

#define CB_SIZE		0x80000
#define HOST_SIZE	(16*1024*1024)
#define FRAME_BUFFER_COUNT	3

extern gcmContextData *context;
extern u32 display_width;
extern u32 display_height;
extern u32 curr_fb;

extern u32 color_pitch;
extern u32 color_offset[FRAME_BUFFER_COUNT];
extern u32 *color_buffer[FRAME_BUFFER_COUNT];

extern u32 depth_pitch;
extern u32 depth_offset;

void setRenderTarget(u32 index);
void init_screen(void *host_addr,u32 size);
void flip();
void rsx_finish();

#endif
