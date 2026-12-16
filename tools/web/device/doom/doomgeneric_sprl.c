// doomgeneric platform layer for the sp-1ral studio console (GPL-2.0, as doomgeneric).
// No SDL: the page calls doomgeneric_Tick() each frame, reads the frame buffer (DG_ScreenBuffer,
// 0x00RRGGBB) when js_frame() fires, and queues keys with sprl_key(). Sound effects go to the page
// as the WAD's own DMX lumps; music goes as MIDI (MUS converted by mus2mid). Built with FEATURE_SOUND.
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

/* Analog input (the SP-1's faders): one mouse event per frame; doom turns by dx and walks by dy
 * for the next tic (g_game.c: mousex -> angleturn, mousey -> forward). */
#include "d_event.h"
EMSCRIPTEN_KEEPALIVE void sprl_mouse(int dx, int dy)
{
	event_t e = { ev_mouse, 0, dx, dy, 0 };
	D_PostEvent(&e);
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

/* ---- sound effects: the page plays the lump (Web Audio), keyed by channel ---- */
#include "i_sound.h"
#include "w_wad.h"
#include "z_zone.h"
#include "m_misc.h"
#include "memio.h"
#include "mus2mid.h"
#include <stdlib.h>
#include <string.h>

EM_JS(void, js_sfx, (int ch, int lump, const unsigned char *d, int len, int vol, int sep),
      { Module.onSfx(ch, lump, HEAPU8.slice(d, d + len), vol, sep); });
EM_JS(void, js_sfx_params, (int ch, int vol, int sep), { Module.onSfxParams(ch, vol, sep); });
EM_JS(void, js_sfx_stop, (int ch), { Module.onSfxStop(ch); });
EM_JS(int, js_sfx_playing, (int ch), { return Module.onSfxPlaying(ch) ? 1 : 0; });
EM_JS(void, js_music, (const unsigned char *d, int len, int loop),
      { Module.onMusic(HEAPU8.slice(d, d + len), !!loop); });
EM_JS(void, js_music_stop, (void), { Module.onMusicStop(); });
EM_JS(void, js_music_volume, (int v), { Module.onMusicVolume(v); });
EM_JS(void, js_music_pause, (int p), { Module.onMusicPause(!!p); });
EM_JS(int, js_music_playing, (void), { return Module.onMusicPlaying() ? 1 : 0; });

int use_libsamplerate = 0;
float libsamplerate_scale = 0.65f;
void I_InitTimidityConfig(void) {}

static snddevice_t devs[] = { SNDDEVICE_SB, SNDDEVICE_PAS, SNDDEVICE_GUS, SNDDEVICE_WAVEBLASTER,
			      SNDDEVICE_SOUNDCANVAS, SNDDEVICE_AWE32, SNDDEVICE_GENMIDI };
static boolean sfx_prefix;

static boolean S_Init(boolean prefix) { sfx_prefix = prefix; return true; }
static void S_Shutdown(void) {}
static void S_Update(void) {}
static void S_CacheSounds(sfxinfo_t *s, int n) { (void)s; (void)n; }
static int S_GetSfxLumpNum(sfxinfo_t *sfx)
{
	char name[9];
	if (sfx->link) sfx = sfx->link;
	M_snprintf(name, sizeof(name), sfx_prefix ? "ds%s" : "%s", sfx->name);
	return W_GetNumForName(name);
}
static int S_StartSound(sfxinfo_t *sfx, int ch, int vol, int sep)
{
	int lump = sfx->lumpnum;
	js_sfx(ch, lump, W_CacheLumpNum(lump, PU_STATIC), W_LumpLength(lump), vol, sep);
	return ch;
}
static void S_UpdateParams(int ch, int vol, int sep) { js_sfx_params(ch, vol, sep); }
static void S_StopSound(int ch) { js_sfx_stop(ch); }
static boolean S_IsPlaying(int ch) { return js_sfx_playing(ch); }

sound_module_t DG_sound_module = {
	devs, sizeof(devs) / sizeof(*devs), S_Init, S_Shutdown, S_GetSfxLumpNum, S_Update,
	S_UpdateParams, S_StartSound, S_StopSound, S_IsPlaying, S_CacheSounds,
};

/* ---- music: MUS -> MIDI here, the page's synth plays it ---- */
struct song { int len; unsigned char d[]; };

static boolean M_Init(void) { return true; }
static void M_Shutdown(void) { js_music_stop(); }
static void M_SetVolume(int v) { js_music_volume(v); }
static void M_Pause(void) { js_music_pause(1); }
static void M_Resume(void) { js_music_pause(0); }
static void *M_Register(void *data, int len)
{
	void *buf = data;
	size_t n = (size_t)len;
	MEMFILE *in = NULL, *out = NULL;
	if (len < 4 || memcmp(data, "MThd", 4)) { /* MUS: convert */
		in = mem_fopen_read(data, len);
		out = mem_fopen_write();
		if (mus2mid(in, out)) { mem_fclose(in); mem_fclose(out); return NULL; }
		mem_get_buf(out, &buf, &n);
	}
	struct song *s = malloc(sizeof(*s) + n);
	if (s) { s->len = (int)n; memcpy(s->d, buf, n); }
	if (in) mem_fclose(in);
	if (out) mem_fclose(out);
	return s;
}
static void M_Unregister(void *h) { free(h); }
static void M_Play(void *h, boolean loop) { if (h) js_music(((struct song *)h)->d, ((struct song *)h)->len, loop); }
static void M_Stop(void) { js_music_stop(); }
static boolean M_IsPlaying(void) { return js_music_playing(); }
static void M_Poll(void) {}

music_module_t DG_music_module = {
	devs, sizeof(devs) / sizeof(*devs), M_Init, M_Shutdown, M_SetVolume, M_Pause, M_Resume,
	M_Register, M_Unregister, M_Play, M_Stop, M_IsPlaying, M_Poll,
};

int main(int argc, char **argv)
{
	doomgeneric_Create(argc, argv);
	return 0; // the page drives doomgeneric_Tick()
}
