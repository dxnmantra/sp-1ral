// doomgeneric platform layer for the sp-1ral studio console (GPL-2.0, as doomgeneric).
// No SDL, no sound: the page calls doomgeneric_Tick() each frame, reads the frame buffer
// (DG_ScreenBuffer, 0x00RRGGBB) when js_frame() fires, and queues keys with sprl_key().
#include "doomgeneric.h"
#include "doomkeys.h"
#include <emscripten.h>

EM_JS(void, js_frame, (const uint32_t *px, int w, int h), { Module.onFrame(px, w, h); });

#define KQ 64
static unsigned short kq[KQ];
static unsigned kr, kw;

EMSCRIPTEN_KEEPALIVE void sprl_key(int pressed, int key)
{
	if (kw - kr < KQ) kq[kw++ % KQ] = (unsigned short)((pressed ? 0x100 : 0) | (key & 0xff));
}

void DG_Init(void) {}
void DG_DrawFrame(void) { js_frame(DG_ScreenBuffer, DOOMGENERIC_RESX, DOOMGENERIC_RESY); }
void DG_SleepMs(uint32_t ms) { (void)ms; }
uint32_t DG_GetTicksMs(void) { return (uint32_t)emscripten_get_now(); }
void DG_SetWindowTitle(const char *title) { (void)title; }

int DG_GetKey(int *pressed, unsigned char *key)
{
	if (kr == kw) return 0;
	unsigned short k = kq[kr++ % KQ];
	*pressed = k >> 8;
	*key = (unsigned char)k;
	return 1;
}

int main(int argc, char **argv)
{
	doomgeneric_Create(argc, argv);
	return 0; // the page drives doomgeneric_Tick()
}
