// DirectSound and DirectInput for the translated game: COM objects the game gets from DirectSoundCreate and
// DirectInput8Create. Same scheme as d3d8.c: an object is a 16-byte guest block [vtable][index], a method is a stub the
// translated code calls through the vtable.
//
// First slice: DirectSound is silent but keeps its books straight (buffers hold the data the game writes, the play cursor
// moves with time so streaming loops make progress); DirectInput has no devices yet.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include "settings.h"
#include "platform.h"

#define ARG(n) gwg_arg(n)
#define G(a) gwg_get32(a)
#define P(a, v) gwg_put32(a, v)
#define DS_OK 0u
#define DSERR_INVALIDPARAM 0x80070057u

typedef struct { const char *name; u32 argbytes; u32 (*fn)(void); } cmethod;

static u32 make_vtable(const char *iface, const cmethod *m, u32 n)
{
	const u32 vt = gwg_alloc(n * 4);
	for (u32 i = 0; i < n; i++) {
		char full[64];
		snprintf(full, sizeof full, "%s::%s", iface, m[i].name);
		const u32 stub = gwg_stub(strdup(full), m[i].argbytes, m[i].fn);
		P(vt + 4 * i, stub);
	}
	return vt;
}

static u32 new_object(u32 vtable, u32 index)
{
	const u32 o = gwg_alloc(16);
	if (!o) return 0;
	P(o, vtable); P(o + 4, index); P(o + 8, 1);          // [vtable][index][refcount]
	return o;
}
static u32 c_addref(void) { const u32 o = ARG(0); P(o + 8, G(o + 8) + 1); return G(o + 8); }
static u32 c_release(void) { const u32 o = ARG(0); const u32 n = G(o + 8); if (n) P(o + 8, n - 1); return n ? n - 1 : 0; }
static u32 c_ok(void) { return DS_OK; }
static u32 c_query(void)                                  // every interface the game asks for is the object itself
{
	const u32 o = ARG(0);
	P(ARG(2), o); P(o + 8, G(o + 8) + 1);
	return DS_OK;
}

// ---- DirectSound ----------------------------------------------------------------------------------------------------
// The game's secondary buffers are mixed by a thread that feeds the console's audio driver, frame after frame (256 samples
// of 6 channels at 48 kHz). A buffer's play position is the mixer's own cursor, so the game's streaming loops (GetCurrentPosition,
// Lock, write) stay in step with what is heard. 8 and 16 bit, mono and stereo, volume, pan and frequency are honoured.
#include <math.h>
#include <pthread.h>
#include <xsdk/audio.h>
#include <xsdk/thread.h>
typedef struct { bool used, primary, playing, looping; u32 data, size, bytes_per_sec, channels, bits, block, frequency; s32 volume, pan; double fpos; } sbuf_t;
#define MAX_SBUF 256
static sbuf_t sbufs[MAX_SBUF];
static u32 ds_vt, dsb_vt, ds_obj;
static pthread_mutex_t smx = PTHREAD_MUTEX_INITIALIZER;
static bool mixer_started;
static float db_gain(s32 hundredths) { if (hundredths >= 0) return 1.0f; if (hundredths < -10000) return 0.0f; return powf(10.0f, (float)hundredths / 2000.0f); }

static void mix_frame(float *fr)
{
	float *L = fr + XSDK_AUDIO_FRONT_LEFT * XSDK_AUDIO_FRAME_SAMPLES, *R = fr + XSDK_AUDIO_FRONT_RIGHT * XSDK_AUDIO_FRAME_SAMPLES;
	const u8 *gm = gwg_guest();
	for (u32 k = 0; k < MAX_SBUF; k++) {
		sbuf_t *b = &sbufs[k];
		if (!b->used || b->primary || !b->playing || !b->data || !b->block) continue;
		const u32 nframes = b->size / b->block;
		if (!nframes) continue;
		const double step = (double)b->frequency / XSDK_AUDIO_RATE_HZ;
		const float g = db_gain(b->volume) * 0.7f * (float)gwg_cfg.volume / 100.0f;
		const float gl = g * (b->pan > 0 ? db_gain(-b->pan) : 1.0f), gr = g * (b->pan < 0 ? db_gain(b->pan) : 1.0f);
		for (u32 i = 0; i < XSDK_AUDIO_FRAME_SAMPLES; i++) {
			const u32 idx = (u32)b->fpos;
			const u8 *p = gm + b->data + (size_t)idx * b->block;
			float l, r;
			if (b->bits == 16) {
				l = (float)(int16_t)(p[0] | p[1] << 8) / 32768.0f;
				r = b->channels > 1 ? (float)(int16_t)(p[2] | p[3] << 8) / 32768.0f : l;
			} else {
				l = ((float)p[0] - 128.0f) / 128.0f;
				r = b->channels > 1 ? ((float)p[1] - 128.0f) / 128.0f : l;
			}
			L[i] += l * gl; R[i] += r * gr;
			b->fpos += step;
			if (b->fpos >= nframes) {
				if (b->looping) b->fpos -= nframes * floor(b->fpos / nframes);
				else { b->playing = false; b->fpos = 0; break; }
			}
		}
	}
	for (u32 i = 0; i < 2 * XSDK_AUDIO_FRAME_SAMPLES; i++) { if (fr[i] > 1.0f) fr[i] = 1.0f; else if (fr[i] < -1.0f) fr[i] = -1.0f; }
}

static void *mixer_main(void *arg)
{
	(void)arg;
	const bool real = xsdk_audio_open(0) >= 0;
	if (!real) xsdk_log_write("audio: the driver would not open, sound is silent");
	for (;;) {
		float *fr = NULL;
		if (real) {
			const NTSTATUS st = xsdk_audio_next_frame(200, &fr);
			if (st == (NTSTATUS)0xC0000008u) break;                   // STATUS_INVALID_HANDLE: closed
			if (st < 0 || !fr) continue;
		} else {
			static float scratch[XSDK_AUDIO_FRAME_FLOATS];
			const int64_t interval = -53330;                          // 5.33 ms
			KeDelayExecutionThread(1, 0, &interval);
			fr = scratch;
		}
		memset(fr, 0, sizeof(float) * XSDK_AUDIO_FRAME_FLOATS);
		pthread_mutex_lock(&smx);
		mix_frame(fr);
		pthread_mutex_unlock(&smx);
		if (real) xsdk_audio_queue_frame();
	}
	return NULL;
}
static void start_mixer(void)
{
	if (mixer_started) return;
	mixer_started = true;
	pthread_t th; pthread_attr_t attr;
	pthread_attr_init(&attr); pthread_attr_setstacksize(&attr, 0x10000);
	if (pthread_create(&th, &attr, mixer_main, NULL)) { xsdk_log_write("audio: no mixer thread"); return; }
	xsdk_thread_place(xsdk_pthread_handle(th), 4);
	pthread_detach(th);
}

static u32 ds_CreateSoundBuffer(void)
{
	const u32 desc = ARG(1), out = ARG(2);
	if (!desc || !out || gwg_get32(desc) < 20) return DSERR_INVALIDPARAM;
	start_mixer();
	pthread_mutex_lock(&smx);
	u32 i = 0;
	while (i < MAX_SBUF && sbufs[i].used) i++;
	if (i == MAX_SBUF) { pthread_mutex_unlock(&smx); return 0x8007000Eu; }
	sbuf_t *b = &sbufs[i];
	memset(b, 0, sizeof *b);
	b->primary = (gwg_get32(desc + 4) & 1) != 0;
	b->size = gwg_get32(desc + 8);
	b->frequency = 22050; b->channels = 2; b->bits = 16;
	const u32 fmt = gwg_get32(desc + 16);
	if (fmt) {
		b->channels = gwg_get16(fmt + 2); b->frequency = gwg_get32(fmt + 4); b->bytes_per_sec = gwg_get32(fmt + 8); b->bits = gwg_get16(fmt + 14);
	}
	if (b->channels != 1 && b->channels != 2) b->channels = 2;
	if (b->bits != 8) b->bits = 16;
	if (!b->frequency) b->frequency = 22050;
	b->block = b->channels * (b->bits / 8);
	if (!b->bytes_per_sec) b->bytes_per_sec = b->frequency * b->block;
	if (!b->primary) {
		b->data = gwg_alloc(b->size ? b->size : 16);
		if (!b->data) { pthread_mutex_unlock(&smx); return 0x8007000Eu; }
		memset(gwg_guest() + b->data, b->bits == 8 ? 0x80 : 0, b->size);
	}
	b->used = true;
	pthread_mutex_unlock(&smx);
	P(out, new_object(dsb_vt, i));
	return DS_OK;
}
static u32 ds_Duplicate(void)
{
	pthread_mutex_lock(&smx);
	const sbuf_t src = sbufs[G(ARG(1) + 4) % MAX_SBUF];
	u32 i = 0;
	while (i < MAX_SBUF && sbufs[i].used) i++;
	if (i == MAX_SBUF) { pthread_mutex_unlock(&smx); return 0x8007000Eu; }
	sbufs[i] = src; sbufs[i].playing = false; sbufs[i].fpos = 0;   // shares the data, as DirectSound's duplicate does
	pthread_mutex_unlock(&smx);
	P(ARG(2), new_object(dsb_vt, i));
	return DS_OK;
}
static u32 ds_GetCaps(void) { const u32 p = ARG(1); if (!p) return DSERR_INVALIDPARAM; memset(gwg_guest() + p + 4, 0, gwg_get32(p) - 4); P(p + 4, 0x1); return DS_OK; }
static u32 ds_GetSpeakerConfig(void) { P(ARG(1), 4); return DS_OK; }

static sbuf_t *sb(void) { return &sbufs[G(ARG(0) + 4) % MAX_SBUF]; }
static u32 play_pos(const sbuf_t *b) { return b->block ? (u32)b->fpos * b->block : 0; }
static u32 dsb_GetCurrentPosition(void)
{
	sbuf_t *b = sb();
	pthread_mutex_lock(&smx);
	const u32 play = play_pos(b);
	pthread_mutex_unlock(&smx);
	if (ARG(1)) P(ARG(1), play);
	if (ARG(2)) P(ARG(2), b->size ? (play + b->bytes_per_sec / 50 / (b->block ? b->block : 1) * (b->block ? b->block : 1)) % b->size : 0);   // the write cursor leads by about 20 ms
	return DS_OK;
}
static u32 dsb_Lock(void)
{
	sbuf_t *b = sb();
	u32 off = ARG(1), bytes = ARG(2);
	if (b->primary || !b->size) { P(ARG(3), 0); P(ARG(4), 0); if (ARG(5)) P(ARG(5), 0); if (ARG(6)) P(ARG(6), 0); return DS_OK; }
	if (ARG(7) & 1) off = play_pos(b);                                                       // DSBLOCK_FROMWRITECURSOR
	if (ARG(7) & 2) bytes = b->size;                                                         // DSBLOCK_ENTIREBUFFER
	if (off >= b->size || bytes > b->size) return DSERR_INVALIDPARAM;
	const u32 first = off + bytes <= b->size ? bytes : b->size - off;
	P(ARG(3), b->data + off); P(ARG(4), first);
	if (ARG(5)) P(ARG(5), first < bytes ? b->data : 0);
	if (ARG(6)) P(ARG(6), bytes - first);
	return DS_OK;
}
static u32 dsb_Play(void)
{
	sbuf_t *b = sb();
	pthread_mutex_lock(&smx);
	b->looping = (ARG(3) & 1) != 0;
	b->playing = !b->primary;
	pthread_mutex_unlock(&smx);
	return DS_OK;
}
static u32 dsb_Stop(void) { sbuf_t *b = sb(); pthread_mutex_lock(&smx); b->playing = false; pthread_mutex_unlock(&smx); return DS_OK; }
static u32 dsb_SetCurrentPosition(void)
{
	sbuf_t *b = sb();
	pthread_mutex_lock(&smx);
	b->fpos = b->block ? (double)(ARG(1) / b->block) : 0.0;
	pthread_mutex_unlock(&smx);
	return DS_OK;
}
static u32 dsb_GetStatus(void)
{
	sbuf_t *b = sb();
	pthread_mutex_lock(&smx);
	const bool playing = b->playing, looping = b->looping;
	pthread_mutex_unlock(&smx);
	P(ARG(1), (playing ? 1u : 0u) | (looping && playing ? 4u : 0u));
	return DS_OK;
}
static u32 dsb_SetVolume(void) { sb()->volume = (s32)ARG(1); return DS_OK; }
static u32 dsb_GetVolume(void) { P(ARG(1), (u32)sb()->volume); return DS_OK; }
static u32 dsb_SetPan(void) { sb()->pan = (s32)ARG(1); return DS_OK; }
static u32 dsb_GetPan(void) { P(ARG(1), (u32)sb()->pan); return DS_OK; }
static u32 dsb_SetFrequency(void) { sbuf_t *b = sb(); b->frequency = ARG(1) ? ARG(1) : b->frequency; return DS_OK; }   // 0 means the buffer's own
static u32 dsb_GetFrequency(void) { P(ARG(1), sb()->frequency); return DS_OK; }
static u32 dsb_GetCaps(void) { const u32 p = ARG(1); const sbuf_t *b = sb(); memset(gwg_guest() + p + 4, 0, gwg_get32(p) - 4); P(p + 8, b->size); return DS_OK; }
static u32 dsb_Release(void)
{
	const u32 o = ARG(0);
	const u32 n = G(o + 8);
	if (n > 1) { P(o + 8, n - 1); return n - 1; }
	P(o + 8, 0);
	pthread_mutex_lock(&smx);
	sbuf_t *b = &sbufs[G(o + 4) % MAX_SBUF];
	b->playing = false;
	if (b->used && b->data) { gwg_free(b->data); b->data = 0; }
	b->used = false;
	pthread_mutex_unlock(&smx);
	return 0;
}

static const cmethod ds_methods[] = {
	{ "QueryInterface", 12, c_query }, { "AddRef", 4, c_addref }, { "Release", 4, c_release },
	{ "CreateSoundBuffer", 16, ds_CreateSoundBuffer }, { "GetCaps", 8, ds_GetCaps }, { "DuplicateSoundBuffer", 12, ds_Duplicate },
	{ "SetCooperativeLevel", 12, c_ok }, { "Compact", 4, c_ok }, { "GetSpeakerConfig", 8, ds_GetSpeakerConfig }, { "SetSpeakerConfig", 8, c_ok },
	{ "Initialize", 8, c_ok },
};
static const cmethod dsb_methods[] = {
	{ "QueryInterface", 12, c_query }, { "AddRef", 4, c_addref }, { "Release", 4, dsb_Release },
	{ "GetCaps", 8, dsb_GetCaps }, { "GetCurrentPosition", 12, dsb_GetCurrentPosition }, { "GetFormat", 16, c_ok },
	{ "GetVolume", 8, dsb_GetVolume }, { "GetPan", 8, dsb_GetPan }, { "GetFrequency", 8, dsb_GetFrequency }, { "GetStatus", 8, dsb_GetStatus },
	{ "Initialize", 12, c_ok }, { "Lock", 32, dsb_Lock }, { "Play", 16, dsb_Play }, { "SetCurrentPosition", 8, dsb_SetCurrentPosition },
	{ "SetFormat", 8, c_ok }, { "SetVolume", 8, dsb_SetVolume }, { "SetPan", 8, dsb_SetPan }, { "SetFrequency", 8, dsb_SetFrequency },
	{ "Stop", 4, dsb_Stop }, { "Unlock", 20, c_ok }, { "Restore", 4, c_ok },
};

// DirectSoundCreate(guid, IDirectSound **, outer)
u32 gwg_dsound_create(void)
{
	if (!ds_vt) {
		ds_vt = make_vtable("IDirectSound", ds_methods, sizeof ds_methods / sizeof ds_methods[0]);
		dsb_vt = make_vtable("IDirectSoundBuffer", dsb_methods, sizeof dsb_methods / sizeof dsb_methods[0]);
		if (!ds_vt || !dsb_vt) return 0x8007000Eu;
	}
	if (!ds_obj) ds_obj = new_object(ds_vt, 0);
	if (!ARG(1) || !ds_obj) return DSERR_INVALIDPARAM;
	P(ARG(1), ds_obj);
	return DS_OK;
}

// ---- DirectInput ----------------------------------------------------------------------------------------------------
// One keyboard (no keys yet) and one game controller, which is the 360 pad: left stick and d-pad as axes and hat,
// A B X Y LB RB Back Start and the two stick clicks as buttons 0..9.
#include <xsdk/kernel.h>
enum { DEV_KEYBOARD = 1, DEV_MOUSE = 2, DEV_PAD = 3 };
static u32 di_vt, did_vt, di_obj;
static bool acquired[8];
static u32 inst_buf;

static u32 di_CreateDevice(void)
{
	const u32 guid = ARG(1), out = ARG(2);
	if (!out) return DSERR_INVALIDPARAM;
	const u32 g0 = guid ? G(guid) : 0;
	const u32 kind = g0 == 0x6F1D2B61u ? DEV_KEYBOARD : g0 == 0x6F1D2B60u ? DEV_MOUSE : DEV_PAD;
	P(out, new_object(did_vt, kind));
	return DS_OK;
}
static u32 di_EnumDevices(void)
{
	const u32 type = ARG(1), cb = ARG(2), ref = ARG(3);
	if (type != 0 && type != 4 && type != 3) return DS_OK;             // all, or game controllers (DI8DEVCLASS_GAMECTRL = 4)
	if (!inst_buf) inst_buf = gwg_alloc(0x250);
	memset(gwg_guest() + inst_buf, 0, 0x250);
	P(inst_buf, 0x244);
	P(inst_buf + 4, 0x0000C0DE);                                       // guidInstance
	P(inst_buf + 20, 0x0000C0DF);                                      // guidProduct
	P(inst_buf + 36, 0x15 | 0x100);                                    // DI8DEVTYPE_GAMEPAD, subtype 1
	memcpy(gwg_guest() + inst_buf + 40, "Xbox 360 Controller", 20);
	memcpy(gwg_guest() + inst_buf + 300, "Xbox 360 Controller", 20);
	u32 args[2] = { inst_buf, ref }, eax = 1;
	gwg_call(cb, 2, args, &eax);
	return DS_OK;
}
static u32 did_kind(void) { return G(ARG(0) + 4); }
static u32 did_Acquire(void) { acquired[did_kind() & 7] = true; return DS_OK; }
static u32 did_Unacquire(void) { acquired[did_kind() & 7] = false; return DS_OK; }
static u32 did_GetDeviceState(void)
{
	const u32 cb = ARG(1), p = ARG(2);
	memset(gwg_guest() + p, 0, cb);
	if (did_kind() != DEV_PAD) return DS_OK;
	INPUT_STATE st;
	if (XamInputGetState(0, 0, &st) != 0 || cb < 52) { P(p + 32, 0xFFFFFFFFu); return DS_OK; }
	const uint16_t b = st.gamepad.buttons;
	P(p, (u32)((int)st.gamepad.thumb_lx + 32768));
	P(p + 4, (u32)(32767 - (int)st.gamepad.thumb_ly));                 // DirectInput's Y grows downwards
	P(p + 8, 32768); P(p + 12, (u32)((int)st.gamepad.thumb_rx + 32768)); P(p + 16, (u32)(32767 - (int)st.gamepad.thumb_ry)); P(p + 20, 32768);
	P(p + 24, 0); P(p + 28, 0);
	u32 pov = 0xFFFFFFFFu;                                             // hundredths of a degree, clockwise from up
	const bool up = b & INPUT_GAMEPAD_DPAD_UP, dn = b & INPUT_GAMEPAD_DPAD_DOWN, lf = b & INPUT_GAMEPAD_DPAD_LEFT, rt = b & INPUT_GAMEPAD_DPAD_RIGHT;
	if (up) pov = rt ? 4500 : lf ? 31500 : 0;
	else if (dn) pov = rt ? 13500 : lf ? 22500 : 18000;
	else if (rt) pov = 9000;
	else if (lf) pov = 27000;
	P(p + 32, pov); P(p + 36, 0xFFFFFFFFu); P(p + 40, 0xFFFFFFFFu); P(p + 44, 0xFFFFFFFFu);
	static const uint16_t map[10] = { INPUT_GAMEPAD_A, INPUT_GAMEPAD_B, INPUT_GAMEPAD_X, INPUT_GAMEPAD_Y, INPUT_GAMEPAD_LEFT_SHOULDER, INPUT_GAMEPAD_RIGHT_SHOULDER,
		INPUT_GAMEPAD_BACK, INPUT_GAMEPAD_START, INPUT_GAMEPAD_LEFT_THUMB, INPUT_GAMEPAD_RIGHT_THUMB };
	for (u32 i = 0; i < 10 && 48 + i < cb; i++) gwg_guest()[p + 48 + i] = (b & map[i]) ? 0x80 : 0;
	return DS_OK;
}
static u32 did_GetCapabilities(void)
{
	const u32 p = ARG(1);
	memset(gwg_guest() + p + 4, 0, gwg_get32(p) - 4);
	P(p + 4, did_kind() == DEV_PAD ? 1 : 0);                           // DIDC_ATTACHED
	P(p + 8, did_kind() == DEV_PAD ? 0x15 : 0x13);
	if (did_kind() == DEV_PAD) { P(p + 12, 6); P(p + 16, 10); P(p + 20, 1); }
	return DS_OK;
}
static u32 did_EnumObjects(void) { return DS_OK; }
static u32 did_Poll(void) { return DS_OK; }

static const cmethod di_methods[] = {
	{ "QueryInterface", 12, c_query }, { "AddRef", 4, c_addref }, { "Release", 4, c_release },
	{ "CreateDevice", 16, di_CreateDevice }, { "EnumDevices", 20, di_EnumDevices }, { "GetDeviceStatus", 8, c_ok },
	{ "RunControlPanel", 12, c_ok }, { "Initialize", 16, c_ok }, { "FindDevice", 16, c_ok },
	{ "EnumDevicesBySemantics", 24, c_ok }, { "ConfigureDevices", 24, c_ok },
};
static const cmethod did_methods[] = {
	{ "QueryInterface", 12, c_query }, { "AddRef", 4, c_addref }, { "Release", 4, c_release },
	{ "GetCapabilities", 8, did_GetCapabilities }, { "EnumObjects", 16, did_EnumObjects }, { "GetProperty", 12, c_ok },
	{ "SetProperty", 12, c_ok }, { "Acquire", 4, did_Acquire }, { "Unacquire", 4, did_Unacquire },
	{ "GetDeviceState", 12, did_GetDeviceState }, { "GetDeviceData", 20, c_ok }, { "SetDataFormat", 8, c_ok },
	{ "SetEventNotification", 8, c_ok }, { "SetCooperativeLevel", 12, c_ok }, { "GetObjectInfo", 16, c_ok },
	{ "GetDeviceInfo", 8, c_ok }, { "RunControlPanel", 12, c_ok }, { "Initialize", 16, c_ok },
	{ "CreateEffect", 16, c_ok }, { "EnumEffects", 16, c_ok }, { "GetEffectInfo", 12, c_ok },
	{ "GetForceFeedbackState", 8, c_ok }, { "SendForceFeedbackCommand", 8, c_ok }, { "EnumCreatedEffectObjects", 16, c_ok },
	{ "Escape", 8, c_ok }, { "Poll", 4, did_Poll }, { "SendDeviceData", 20, c_ok },
};

// DirectInput8Create(hinst, version, riid, void **out, outer)
u32 gwg_dinput_create(void)
{
	if (!di_vt) {
		di_vt = make_vtable("IDirectInput8", di_methods, sizeof di_methods / sizeof di_methods[0]);
		did_vt = make_vtable("IDirectInputDevice8", did_methods, sizeof did_methods / sizeof did_methods[0]);
		if (!di_vt || !did_vt) return 0x8007000Eu;
	}
	if (!di_obj) di_obj = new_object(di_vt, 0);
	if (!ARG(3) || !di_obj) return DSERR_INVALIDPARAM;
	P(ARG(3), di_obj);
	return DS_OK;
}

// ---- the JVS I/O board on COM2 ---------------------------------------------------------------------------------------
// The game talks JVS to its arcade I/O board over COM2 and shows "I/O ERROR" without an answer. This is the same
// emulated board the PC shim uses: reset/address/ID/features, switches, coins, and the Type X node-0 commands, driven by
// the 360 pad (d-pad and left stick move, A shot, B bomb, X and Y buttons 3 and 4, Start start, Back coin, LB service,
// RB test). The platform's file calls route COM2 here.
static u8 jv_addr, jv_rx[1024], jv_last[512];
static u32 jv_rxlen, jv_rxpos, jv_lastlen;
static int jv_coins[2];
static bool jv_coin_prev[2];

void gwg_jvs_open(void) { jv_addr = 0; jv_rxlen = jv_rxpos = 0; }
bool gwg_jvs_addressed(void) { return jv_addr != 0; }
u32 gwg_jvs_pending(void) { return jv_rxlen - jv_rxpos; }
u32 gwg_jvs_read(u8 *out, u32 n)
{
	const u32 take = gwg_jvs_pending() < n ? gwg_jvs_pending() : n;
	memcpy(out, jv_rx + jv_rxpos, take);
	jv_rxpos += take;
	if (jv_rxpos >= jv_rxlen) jv_rxpos = jv_rxlen = 0;
	return take;
}

static void jv_put(u8 *out, u32 *n, u8 v)
{
	if (v == 0xE0 || v == 0xD0) { out[(*n)++] = 0xD0; out[(*n)++] = (u8)(v - 1); } else out[(*n)++] = v;
}
static void jv_reply(const u8 *payload, u32 plen)                      // payload = status + reports
{
	u8 out[600]; u32 n = 0; u8 sum = 0;
	out[n++] = 0xE0;
	jv_put(out, &n, 0x00);
	jv_put(out, &n, (u8)(plen + 1)); sum += (u8)(plen + 1);
	for (u32 i = 0; i < plen; i++) { jv_put(out, &n, payload[i]); sum += payload[i]; }
	jv_put(out, &n, sum);
	memcpy(jv_last, out, n); jv_lastlen = n;
	if (jv_rxlen + n <= sizeof jv_rx) { memcpy(jv_rx + jv_rxlen, out, n); jv_rxlen += n; }
}

// a pad as JVS player bytes: byte 0 = start service up down left right push1 push2, byte 1 = push3 push4. The buttons are the
// player's (menu.c, gwg_cfg); the second pad is player 2. Rapid fire taps push1 (shot) at the autofire rate while it is held, and
// a held shot or bomb takes priority over it.
static void jv_pad(int pad, u8 *b0, u8 *b1, bool *coin, bool *test)
{
	*b0 = *b1 = 0; *coin = *test = false;
	INPUT_STATE st;
	if (XamInputGetState(0, (u32)pad, &st) != 0) return;
	const gwg_settings_t *c = &gwg_cfg;
	const int lx = st.gamepad.thumb_lx, ly = st.gamepad.thumb_ly;
	const uint16_t b = st.gamepad.buttons;
	const bool shot = gwg_pad_down(&st, c->map[BTN_SHOT]), bomb = gwg_pad_down(&st, c->map[BTN_BOMB]), rapid = gwg_pad_down(&st, c->map[BTN_RAPID]);
	bool fire = shot;
	static u64 since[2]; static bool active[2];
	if (rapid && !shot && !bomb) {
		u64 now = 0; KeQuerySystemTime(&now);
		if (!active[pad & 1]) { active[pad & 1] = true; since[pad & 1] = now; }        // the first shot goes out at once
		const u64 cycle = 10000000ull / (c->autofire_rate ? c->autofire_rate : 15);
		if ((now - since[pad & 1]) % cycle < cycle / 2) fire = true;
	} else active[pad & 1] = false;
	u8 a = 0, k = 0;                      // k: push3 and push4, which the game does not use
	if (gwg_pad_down(&st, c->map[BTN_START])) a |= 0x80;
	if (gwg_pad_down(&st, c->map[BTN_SERVICE])) a |= 0x40;
	if ((b & INPUT_GAMEPAD_DPAD_UP) || ly > 16000) a |= 0x20;
	if ((b & INPUT_GAMEPAD_DPAD_DOWN) || ly < -16000) a |= 0x10;
	if ((b & INPUT_GAMEPAD_DPAD_LEFT) || lx < -16000) a |= 0x08;
	if ((b & INPUT_GAMEPAD_DPAD_RIGHT) || lx > 16000) a |= 0x04;
	if (fire) a |= 0x02;
	if (bomb) a |= 0x01;
	*b0 = a; *b1 = k;
	*coin = gwg_pad_down(&st, c->map[BTN_COIN]);
	*test = gwg_pad_down(&st, c->map[BTN_TEST]);
}

static void jv_request(u8 node, const u8 *d, u32 n)
{
	u8 rep[512]; u32 r = 0, i = 0;
	if (node == 0x00) {                                                // Type X commands to the board itself: a bare report 01 each
		rep[r++] = 0x01;
		while (i < n) {
			const u8 cmd = d[i++];
			if (cmd == 0x05) i += 2;
			rep[r++] = 0x01;
			if (cmd != 0x04 && cmd != 0x05) break;
		}
		jv_reply(rep, r);
		return;
	}
	if (node != 0xFF && (jv_addr == 0 || node != jv_addr)) return;
	rep[r++] = 0x01;
	u8 pa[2], pb[2]; bool coin[2], tst[2];
	jv_pad(0, &pa[0], &pb[0], &coin[0], &tst[0]);
	jv_pad(1, &pa[1], &pb[1], &coin[1], &tst[1]);
	const bool test = tst[0] || tst[1];
	for (int q = 0; q < 2; q++) {
		if (coin[q] && !jv_coin_prev[q] && jv_coins[q] < 0x3FFF) jv_coins[q]++;
		jv_coin_prev[q] = coin[q];
	}
	while (i < n) {
		const u8 cmd = d[i++];
		switch (cmd) {
		case 0xF0: i++; jv_addr = 0; return;                           // reset: no reply
		case 0xF1: jv_addr = d[i++]; rep[r++] = 0x01; break;
		case 0xF2: i++; rep[r++] = 0x01; break;
		case 0x10: {
			static const char id[] = "SEGA ENTERPRISES,LTD.;I/O BD JVS;837-13551;Ver1.00";
			rep[r++] = 0x01; memcpy(rep + r, id, sizeof id); r += sizeof id; break; }
		case 0x11: rep[r++] = 0x01; rep[r++] = 0x13; break;
		case 0x12: rep[r++] = 0x01; rep[r++] = 0x30; break;
		case 0x13: rep[r++] = 0x01; rep[r++] = 0x10; break;
		case 0x14: {
			static const u8 f[] = { 0x01, 2, 13, 0, 0x02, 2, 0, 0, 0x03, 8, 10, 0, 0x12, 6, 0, 0, 0x00 };
			rep[r++] = 0x01; memcpy(rep + r, f, sizeof f); r += sizeof f; break; }
		case 0x15: while (i < n && d[i]) i++; i++; rep[r++] = 0x01; break;
		case 0x20: {
			const u32 players = d[i++], bytes = d[i++];
			rep[r++] = 0x01;
			rep[r++] = test ? 0x80 : 0x00;
			for (u32 p = 0; p < players; p++)
				for (u32 k = 0; k < bytes; k++) rep[r++] = p < 2 ? (k == 0 ? pa[p] : k == 1 ? pb[p] : 0) : 0;
			break; }
		case 0x21: {
			const u32 slots = d[i++];
			rep[r++] = 0x01;
			for (u32 s = 0; s < slots; s++) { const int c = s < 2 ? jv_coins[s] : 0; rep[r++] = (u8)((c >> 8) & 0x3F); rep[r++] = (u8)c; }
			break; }
		case 0x22: { const u32 ch = d[i++]; rep[r++] = 0x01; for (u32 k = 0; k < ch; k++) { rep[r++] = 0x80; rep[r++] = 0x00; } break; }
		case 0x2F:
			if (jv_lastlen && jv_rxlen + jv_lastlen <= sizeof jv_rx) { memcpy(jv_rx + jv_rxlen, jv_last, jv_lastlen); jv_rxlen += jv_lastlen; }
			return;
		case 0x30: case 0x31: {
			const int s = d[i] - 1, amt = (d[i + 1] << 8) | d[i + 2];
			i += 3;
			if (s >= 0 && s < 2) { jv_coins[s] += cmd == 0x31 ? amt : -amt; if (jv_coins[s] < 0) jv_coins[s] = 0; }
			rep[r++] = 0x01; break; }
		case 0x32: { const u32 cnt = d[i++]; i += cnt; rep[r++] = 0x01; break; }
		case 0x37: i += 1; rep[r++] = 0x01; break;
		case 0x38: i += 2; rep[r++] = 0x01; break;
		default: rep[r++] = 0x02; i = n; break;                         // parameter error
		}
	}
	jv_reply(rep, r);
}

// game -> board: the raw bytes written to COM2 (E0 starts a packet, D0 escapes)
void gwg_jvs_write(const u8 *b, u32 len)
{
	static u8 pkt[600]; static u32 plen; static bool inpkt, esc;
	for (u32 k = 0; k < len; k++) {
		u8 v = b[k];
		if (v == 0xE0) { inpkt = true; plen = 0; esc = false; continue; }
		if (!inpkt) continue;
		if (v == 0xD0) { esc = true; continue; }
		if (esc) { v++; esc = false; }
		if (plen < sizeof pkt) pkt[plen++] = v;
		if (plen >= 2 && plen == (u32)pkt[1] + 2) {                    // node, len, data..., sum (len counts data + sum)
			u8 sum = 0;
			for (u32 i = 0; i + 1 < plen; i++) sum += pkt[i];
			if (sum == pkt[plen - 1]) jv_request(pkt[0], pkt + 2, pkt[1] - 1u);
			inpkt = false;
		}
	}
}

// ---- DirectMusic ----------------------------------------------------------------------------------------------------
// The game creates a DirectMusic loader and performance before it sets any sound up, and gave up on sound when they were
// refused. These stand-ins accept the setup and play nothing: InitAudio and SetSearchDirectory succeed, anything that
// would hand back an object fails with its out pointer cleared, and every call is logged (the first ones) so what the game
// asks DirectMusic for is visible.
static u32 dm_log_budget = 300;
static u32 dm_generic(void)
{
	const char *n = gwg_current_stub();
	if (dm_log_budget) { dm_log_budget--; xsdk_log_write("dmusic: %s(%08X, %08X, %08X, %08X, %08X)", n, (unsigned)ARG(1), (unsigned)ARG(2), (unsigned)ARG(3), (unsigned)ARG(4), (unsigned)ARG(5)); }
	if (strstr(n, "::GetObject")) { if (ARG(3)) P(ARG(3), 0); return 0x80004005u; }
	if (strstr(n, "::LoadObjectFromFile")) { if (ARG(4)) P(ARG(4), 0); return 0x80004005u; }
	if (strstr(n, "::CreateStandardAudioPath")) { if (ARG(5)) P(ARG(5), 0); return 0x80004005u; }
	if (strstr(n, "::GetDefaultAudioPath")) { if (ARG(1)) P(ARG(1), 0); return 0x80004005u; }
	if (strstr(n, "::PlaySegmentEx") || strstr(n, "::StopEx")) return 0x80004005u;
	return DS_OK;
}
#define DM(name, args) { name, (args) * 4 + 4, dm_generic }
static const cmethod dmloader_m[] = {
	{ "QueryInterface", 12, c_query }, { "AddRef", 4, c_addref }, { "Release", 4, c_release },
	DM("GetObject", 3), DM("SetObject", 1), DM("SetSearchDirectory", 3), DM("ScanDirectory", 3), DM("CacheObject", 1), DM("ReleaseObject", 1),
	DM("ClearCache", 1), DM("EnableGarbageCollector", 1), DM("EnumObject", 3), DM("CollectGarbage", 0), DM("ReleaseObjectByUnknown", 1), DM("LoadObjectFromFile", 4),
};
static const cmethod dmperf_m[] = {
	{ "QueryInterface", 12, c_query }, { "AddRef", 4, c_addref }, { "Release", 4, c_release },
	DM("Init", 3), DM("PlaySegment", 5), DM("Stop", 4), DM("GetSegmentState", 2), DM("SetPrepareTime", 1), DM("GetPrepareTime", 1), DM("SetBumperLength", 1),
	DM("GetBumperLength", 1), DM("SendPMsg", 1), DM("MusicToReferenceTime", 2), DM("ReferenceToMusicTime", 3), DM("IsPlaying", 2), DM("GetTime", 2),
	DM("AllocPMsg", 2), DM("FreePMsg", 1), DM("GetGraph", 1), DM("SetGraph", 1), DM("SetNotificationHandle", 3), DM("GetNotificationPMsg", 1),
	DM("AddNotificationType", 1), DM("RemoveNotificationType", 1), DM("AddPort", 1), DM("RemovePort", 1), DM("AssignPChannelBlock", 3), DM("AssignPChannel", 4),
	DM("PChannelInfo", 4), DM("DownloadInstrument", 8), DM("Invalidate", 2), DM("GetParam", 6), DM("SetParam", 5), DM("GetGlobalParam", 3), DM("SetGlobalParam", 3),
	DM("GetLatencyTime", 1), DM("GetQueueTime", 1), DM("AdjustTime", 2), DM("CloseDown", 0), DM("GetResolvedTime", 4), DM("MIDIToMusic", 5), DM("MusicToMIDI", 5),
	DM("TimeToRhythm", 6), DM("RhythmToTime", 6),
	DM("InitAudio", 7), DM("PlaySegmentEx", 9), DM("StopEx", 4), DM("ClonePMsg", 2), DM("CreateAudioPath", 3), DM("CreateStandardAudioPath", 5),
	DM("SetDefaultAudioPath", 1), DM("GetDefaultAudioPath", 1), DM("GetParamEx", 7),
};
// CoCreateInstance for the two DirectMusic classes; anything else is refused (0x80040154)
u32 gwg_dmusic_create(u32 clsid, u32 iid, u32 ppv)
{
	(void)iid;
	const u32 c = G(clsid);
	if (c != 0xD2AC2892u && c != 0xD2AC2881u) return 0x80040154u;
	static u32 vt_loader, vt_perf;
	if (!vt_loader) { vt_loader = make_vtable("IDirectMusicLoader8", dmloader_m, sizeof dmloader_m / sizeof dmloader_m[0]); vt_perf = make_vtable("IDirectMusicPerformance8", dmperf_m, sizeof dmperf_m / sizeof dmperf_m[0]); }
	const u32 o = new_object(c == 0xD2AC2892u ? vt_loader : vt_perf, 0);
	if (!o || !vt_loader || !vt_perf) return 0x8007000Eu;
	P(ppv, o);
	xsdk_log_write("dmusic: created %s", c == 0xD2AC2892u ? "IDirectMusicLoader8" : "IDirectMusicPerformance8");
	return DS_OK;
}
