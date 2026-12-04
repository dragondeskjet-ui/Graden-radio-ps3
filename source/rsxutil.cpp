#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <malloc.h>
#include <ppu-types.h>

#include <sys/event_queue.h>
#include <sysutil/video.h>

#include "rsxutil.h"
#include "log.h"

#define GCM_PREPARED_BUFFER_INDEX	65
#define GCM_BUFFER_STATUS_INDEX		66
#define GCM_LABEL_INDEX			255
#define MAX_BUFFER_QUEUE_SIZE		1
#define BUFFER_IDLE			0
#define BUFFER_BUSY			1

videoResolution res;
gcmContextData *context = NULL;

u32 curr_fb = 0;

u32 display_width;
u32 display_height;

u32 depth_pitch;
u32 depth_offset;
u32 *depth_buffer;

u32 color_pitch;
u32 color_offset[FRAME_BUFFER_COUNT];
u32 *color_buffer[FRAME_BUFFER_COUNT];

static u32 sLabelVal = 1;
static volatile u32 fbOnDisplay = 0;
static volatile u32 fbFlipped = 0;
static volatile bool fbOnFlip = false;
static volatile u8 prepQid[FRAME_BUFFER_COUNT];
static sys_event_queue_t flipEventQueue;
static sys_event_port_t flipEventPort;
static gcmSurface sf;

extern "C" {
static void flipHandler(const u32 head)
{
	(void)head;
	u32 v = fbFlipped;
	for (u32 i = fbOnDisplay; i != v; i = (i + 1) % FRAME_BUFFER_COUNT)
		*((vu32 *)gcmGetLabelAddress(GCM_BUFFER_STATUS_INDEX + i)) = BUFFER_IDLE;
	fbOnDisplay = v;
	fbOnFlip = false;
	sysEventPortSend(flipEventPort, 0, 0, 0);
}

static void vblankHandler(const u32 head)
{
	(void)head;
	u32 data = *((vu32 *)gcmGetLabelAddress(GCM_PREPARED_BUFFER_INDEX));
	u32 bufferToFlip = (data >> 8) & 0xff;
	if (!fbOnFlip && bufferToFlip != fbOnDisplay && bufferToFlip < FRAME_BUFFER_COUNT) {
		u32 indexToFlip = prepQid[bufferToFlip] & 0x07;
		if (gcmSetFlipImmediate(indexToFlip) == 0) {
			fbFlipped = bufferToFlip;
			fbOnFlip = true;
		}
	}
}
}

static void syncPPUGPU()
{
	vu32 *label = (vu32 *)gcmGetLabelAddress(GCM_PREPARED_BUFFER_INDEX);
	int warns = 0;
	while (((curr_fb + FRAME_BUFFER_COUNT - (((*label) >> 8) & 0xff)) % FRAME_BUFFER_COUNT) > MAX_BUFFER_QUEUE_SIZE) {
		sys_event_t event;
		s32 rc = sysEventQueueReceive(flipEventQueue, &event, 1000000);
		sysEventQueueDrain(flipEventQueue);
		if (rc != 0 && warns < 3) {
			warns++;
			gcmControlRegister volatile *ctrl = gcmGetControlRegister();
			u32 boff = 0, coff = 0, eoff = 0;
			if (context) {
				rsxAddressToOffset(context->begin, &boff);
				rsxAddressToOffset(context->current, &coff);
				rsxAddressToOffset(context->end, &eoff);
			}
			u32 l70 = *((vu32 *)gcmGetLabelAddress(70));
			u32 b0 = *((vu32 *)gcmGetLabelAddress(GCM_BUFFER_STATUS_INDEX + 0));
			u32 b1 = *((vu32 *)gcmGetLabelAddress(GCM_BUFFER_STATUS_INDEX + 1));
			u32 b2 = *((vu32 *)gcmGetLabelAddress(GCM_BUFFER_STATUS_INDEX + 2));
			rg_log("syncPPUGPU >1s: curr=%u prep=%08x disp=%u onFlip=%d get=%08x put=%08x ref=%08x | b=%08x c=%08x e=%08x | pass=%08x st=%u,%u,%u",
			       curr_fb, *label, fbOnDisplay, (int)fbOnFlip,
			       ctrl ? ctrl->get : 0, ctrl ? ctrl->put : 0, ctrl ? ctrl->ref : 0,
			       boff, coff, eoff, l70, b0, b1, b2);
		}
	}
}

static void waitFinish()
{
	rsxSetWriteBackendLabel(context, GCM_LABEL_INDEX, sLabelVal);
	rsxFlushBuffer(context);
	while (*(vu32 *)gcmGetLabelAddress(GCM_LABEL_INDEX) != sLabelVal)
		usleep(30);
	++sLabelVal;
}

static void waitRSXIdle()
{
	rsxSetWriteBackendLabel(context, GCM_LABEL_INDEX, sLabelVal);
	rsxSetWaitLabel(context, GCM_LABEL_INDEX, sLabelVal);
	++sLabelVal;
	waitFinish();
}

void setRenderTarget(u32 index)
{
	sf.colorOffset[0] = color_offset[index];
	rsxSetSurface(context, &sf);
}

void init_screen(void *host_addr, u32 size)
{
	gcmInitDefaultFifoMode(GCM_DEFAULT_FIFO_MODE_CONDITIONAL);
	rsxInit(&context, CB_SIZE, size, host_addr);

	videoState state;
	videoGetState(0, 0, &state);
	videoGetResolution(state.displayMode.resolution, &res);

	videoConfiguration vconfig;
	memset(&vconfig, 0, sizeof(videoConfiguration));
	vconfig.resolution = state.displayMode.resolution;
	vconfig.format = VIDEO_BUFFER_FORMAT_XRGB;
	vconfig.pitch = res.width * sizeof(u32);

	waitRSXIdle();
	videoConfigure(0, &vconfig, NULL, 0);
	videoGetState(0, 0, &state);

	gcmSetFlipMode(GCM_FLIP_HSYNC);

	display_width = res.width;
	display_height = res.height;

	color_pitch = display_width * sizeof(u32);
	for (u32 i = 0; i < FRAME_BUFFER_COUNT; i++) {
		color_buffer[i] = (u32 *)rsxMemalign(64, (display_height * color_pitch));
		rsxAddressToOffset(color_buffer[i], &color_offset[i]);
		gcmSetDisplayBuffer(i, color_offset[i], color_pitch, display_width, display_height);
	}

	depth_pitch = display_width * sizeof(u32);
	depth_buffer = (u32 *)rsxMemalign(64, (display_height * depth_pitch) * 2);
	rsxAddressToOffset(depth_buffer, &depth_offset);

	fbOnDisplay = 0;
	fbFlipped = 0;
	fbOnFlip = false;
	for (u32 i = 0; i < FRAME_BUFFER_COUNT; i++) {
		*((vu32 *)gcmGetLabelAddress(GCM_BUFFER_STATUS_INDEX + i)) = BUFFER_IDLE;
		prepQid[i] = 0;
	}
	*((vu32 *)gcmGetLabelAddress(70)) = 0;
	*((vu32 *)gcmGetLabelAddress(GCM_PREPARED_BUFFER_INDEX)) = (fbOnDisplay << 8);
	*((vu32 *)gcmGetLabelAddress(GCM_BUFFER_STATUS_INDEX + fbOnDisplay)) = BUFFER_BUSY;

	curr_fb = (fbOnDisplay + 1) % FRAME_BUFFER_COUNT;

	sys_event_queue_attr_t queueAttr = { SYS_EVENT_QUEUE_PRIO, SYS_EVENT_QUEUE_PPU, "\0" };
	sysEventQueueCreate(&flipEventQueue, &queueAttr, SYS_EVENT_QUEUE_KEY_LOCAL, 32);
	sysEventPortCreate(&flipEventPort, SYS_EVENT_PORT_LOCAL, SYS_EVENT_PORT_NO_NAME);
	sysEventPortConnectLocal(flipEventPort, flipEventQueue);
	gcmSetFlipHandler(flipHandler);
	gcmSetVBlankHandler(vblankHandler);

	memset(&sf, 0, sizeof(sf));
	sf.colorFormat = GCM_SURFACE_X8R8G8B8;
	sf.colorTarget = GCM_SURFACE_TARGET_0;
	sf.colorLocation[0] = GCM_LOCATION_RSX;
	sf.colorOffset[0] = color_offset[curr_fb];
	sf.colorPitch[0] = color_pitch;
	for (u32 i = 1; i < 4; i++) {
		sf.colorLocation[i] = GCM_LOCATION_RSX;
		sf.colorOffset[i] = color_offset[curr_fb];
		sf.colorPitch[i] = 64;
	}
	sf.depthFormat = GCM_SURFACE_ZETA_Z16;
	sf.depthLocation = GCM_LOCATION_RSX;
	sf.depthOffset = depth_offset;
	sf.depthPitch = depth_pitch;
	sf.type = GCM_SURFACE_TYPE_LINEAR;
	sf.antiAlias = GCM_SURFACE_CENTER_1;
	sf.width = display_width;
	sf.height = display_height;
	sf.x = 0;
	sf.y = 0;

	rsxSetWriteCommandLabel(context, GCM_BUFFER_STATUS_INDEX + curr_fb, BUFFER_BUSY);
}

void flip()
{
	rsxSetWriteCommandLabel(context, 70, 0xF0000006u | (curr_fb << 8));
	s32 qid = (s32)gcmSetPrepareFlip(context, curr_fb);
	while (qid < 0) {
		usleep(100);
		qid = (s32)gcmSetPrepareFlip(context, curr_fb);
	}
	prepQid[curr_fb] = (u8)qid;
	__sync_synchronize();

	rsxSetWriteBackendLabel(context, GCM_PREPARED_BUFFER_INDEX, ((curr_fb << 8) | (u32)qid));
	rsxFlushBuffer(context);

	syncPPUGPU();

	curr_fb = (curr_fb + 1) % FRAME_BUFFER_COUNT;
	rsxSetWaitLabel(context, GCM_BUFFER_STATUS_INDEX + curr_fb, BUFFER_IDLE);
	rsxSetWriteCommandLabel(context, GCM_BUFFER_STATUS_INDEX + curr_fb, BUFFER_BUSY);
	setRenderTarget(curr_fb);
}

void rsx_finish()
{
	if (context) {
		rsxFinish(context, 1);
		u32 data = *((vu32 *)gcmGetLabelAddress(GCM_PREPARED_BUFFER_INDEX));
		u32 lastBuffer = (data >> 8);
		for (int n = 0; n < 5000 && lastBuffer != fbOnDisplay; n++)
			usleep(100);
	}
	gcmSetFlipHandler(NULL);
	gcmSetVBlankHandler(NULL);
}
