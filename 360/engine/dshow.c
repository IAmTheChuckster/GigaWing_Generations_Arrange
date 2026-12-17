// A stand-in for the DirectShow filter graph the game uses to play its intro and ending movies.
//
// The game builds the graph itself: CoCreateInstance(CLSID_FilterGraph), AddFilter(its own renderer filter),
// AddSourceFilter("demo.mpg"), Render(output pin), then asks for IMediaControl, IMediaPosition and IMediaEvent and polls
// the event every frame. Everything on the far side of that (file parsing, MPEG decoding) is ours: pl_mpeg decodes the
// stream and each decoded frame is handed to the game's own renderer through the real IMemInputPin::Receive, as an
// RGB24 bottom-up sample, the way DirectShow's video decoder would have. The game's filter then copies it to its texture.
//
// There is no thread: frames are pumped from IMediaEvent::GetEvent, which the game calls once per frame. The movie files
// have no audio stream.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include "platform.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#define PL_MPEG_IMPLEMENTATION
#include "pl_mpeg.h"
#pragma GCC diagnostic pop

#define ARG(n) gwg_arg(n)
#define G(a) gwg_get32(a)
#define P(a, v) gwg_put32(a, v)
#define S_OK_ 0u
#define S_FALSE_ 1u
#define E_NOINTERFACE_ 0x80004002u
#define E_NOTIMPL_ 0x80004001u
#define E_ABORT_ 0x80004004u
#define VFW_E_NOT_FOUND 0x80040216u
#define VFW_E_SAMPLE_TIME_NOT_SET 0x80040249u
#define VFW_E_MEDIA_TIME_NOT_SET 0x80040251u
#define REGDB_E_CLASSNOTREG_ 0x80040154u

typedef struct { const char *name; u32 argbytes; u32 (*fn)(void); } cmethod;

static u32 make_vtable(const char *iface, const cmethod *m, u32 n)
{
	const u32 vt = gwg_alloc(n * 4);
	for (u32 i = 0; i < n; i++) {
		char full[64];
		snprintf(full, sizeof full, "%s::%s", iface, m[i].name);
		P(vt + 4 * i, gwg_stub(strdup(full), m[i].argbytes, m[i].fn));
	}
	return vt;
}
static u32 new_object(u32 vtable)
{
	const u32 o = gwg_alloc(16);
	if (o) { P(o, vtable); P(o + 4, 0); P(o + 8, 1); }
	return o;
}
static u32 now_ms(void) { u64 t = 0; KeQuerySystemTime(&t); return (u32)(t / 10000); }
static void put_bytes(u32 a, const u8 *b, u32 n) { memcpy(gwg_guest() + a, b, n); }
static const u8 GUID_VIDEO[16] = { 0x76, 0x69, 0x64, 0x73, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
static const u8 GUID_RGB24[16] = { 0x7D, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11, 0x9F, 0x53, 0, 0x20, 0xAF, 0x0B, 0xA7, 0x70 };
static const u8 GUID_VIDEOINFO[16] = { 0x80, 0x9F, 0x58, 0x05, 0x56, 0xC3, 0xCE, 0x11, 0xBF, 0x01, 0, 0xAA, 0, 0x55, 0x59, 0x5A };
static const u8 GUID_MEMINPUT[16] = { 0x9D, 0x68, 0xA8, 0x56, 0xD4, 0x0A, 0xCE, 0x11, 0xB0, 0x3A, 0, 0x20, 0xAF, 0x0B, 0xA7, 0x70 };

typedef struct {
	u32 fstate;                                  // the renderer's state: 0 stopped, 1 paused, 2 running
	bool open, connected, running, ended, eos_sent, complete_posted, fresh;
	u32 graph, srcfilter, srcpin, mc, mp, me, sink, sample;           // our objects
	u32 rend, rend_pin, rend_in;                                      // the game's filter, its pin, its IMemInputPin
	u32 w, h, pitch, buf, mt;                                         // video geometry, the sample's bytes, the media type
	u8 *file; size_t file_len;
	plm_t *plm; const plm_frame_t *got;
	double fps;
	u32 last_ms, eos_ms, delivered, run_ms;
	u32 ev[16][3]; u32 ev_n;
	u32 log_n;
} movie_t;
static movie_t mv;

static u32 vt_graph, vt_filter, vt_pin, vt_mc, vt_mp, vt_me, vt_sink, vt_sample;
static u32 wname_in;                                                 // L"In"

static void post_event(u32 code, u32 p1, u32 p2)
{
	if (mv.ev_n < 16) { mv.ev[mv.ev_n][0] = code; mv.ev[mv.ev_n][1] = p1; mv.ev[mv.ev_n][2] = p2; mv.ev_n++; }
}

// What the graph manager does when the last reference goes: stop, disconnect, let go of the filter and its pins.
static u32 guest(u32 fn_slot_obj, u32 slot, u32 nargs, const u32 *args);
static void shutdown_graph(void)
{
	if (!mv.rend) return;
	const u32 a[3] = { mv.rend, 0, 0 };
	if (mv.fstate) guest(mv.rend, 4, 1, a);                         // Stop
	if (mv.connected) { const u32 d[1] = { mv.rend_pin }; guest(mv.rend_pin, 5, 1, d); }   // Disconnect
	if (mv.rend_in) { const u32 r[1] = { mv.rend_in }; guest(mv.rend_in, 2, 1, r); }
	if (mv.rend_pin) { const u32 r[1] = { mv.rend_pin }; guest(mv.rend_pin, 2, 1, r); }
	guest(mv.rend, 13, 3, a);                                       // JoinFilterGraph(NULL, NULL)
	guest(mv.rend, 2, 1, a);                                        // Release: the filter goes if the game let go of it already
	mv.rend = mv.rend_pin = mv.rend_in = 0; mv.connected = false;
}
static void close_movie(void)
{
	if (mv.plm) plm_destroy(mv.plm);
	free(mv.file);
	memset(&mv, 0, sizeof mv);
}

// ---- common IUnknown --------------------------------------------------------------------------------------------------
static u32 c_addref(void) { const u32 o = ARG(0); P(o + 8, G(o + 8) + 1); return G(o + 8); }
static u32 c_release(void)
{
	const u32 o = ARG(0), n = G(o + 8);
	if (n) P(o + 8, n - 1);
	if (o == mv.graph && n == 1) { shutdown_graph(); close_movie(); }
	return n ? n - 1 : 0;
}
static u32 c_ok(void) { return S_OK_; }
static u32 c_notimpl(void) { return E_NOTIMPL_; }

// every interface of the graph has its own object (the vtables differ), picked by the IID asked for
static u32 query(u32 self, u32 iid, u32 out)
{
	const u32 d1 = G(iid), d2 = G(iid + 4);
	u32 o = 0;
	if (d1 == 0 || d1 == 0x56A868A9 || d1 == 0x56A8689F) o = mv.graph;       // IUnknown, IGraphBuilder, IFilterGraph
	else if (d1 == 0x56A868B1) o = mv.mc;                                     // IMediaControl
	else if (d1 == 0x56A868B2) o = mv.mp;                                     // IMediaPosition
	else if (d1 == 0x56A868B6 || d1 == 0x56A868C0) o = mv.me;                 // IMediaEvent(Ex)
	else if (d1 == 0x56A868A2) o = mv.sink;                                   // IMediaEventSink
	(void)d2;
	if (!o) { if (out) P(out, 0); if (d1 != 0x36B73884u) xsdk_log_write("dshow: QueryInterface %08X refused", (unsigned)d1); return E_NOINTERFACE_; }
	(void)self;
	P(out, o); P(o + 8, G(o + 8) + 1);
	return S_OK_;
}
static u32 c_query(void) { return query(ARG(0), ARG(1), ARG(2)); }

// ---- the game's renderer ----------------------------------------------------------------------------------------------
static u32 guest(u32 fn_slot_obj, u32 slot, u32 nargs, const u32 *args)
{
	return gwg_call_guest(G(G(fn_slot_obj) + 4 * slot), nargs, args);
}

static bool deliver(const plm_frame_t *f)
{
	if (!mv.rend_in) return false;
	plm_frame_to_bgr((plm_frame_t *)f, gwg_guest() + mv.buf + (mv.h - 1) * mv.pitch, -(int)mv.pitch);
	const u32 a[2] = { mv.rend_in, mv.sample };
	const u32 hr = guest(mv.rend_in, 6, 2, a);                     // IMemInputPin::Receive
	if (hr != S_OK_ && mv.log_n < 6) { mv.log_n++; xsdk_log_write("dshow: Receive refused (%08X)", (unsigned)hr); }
	mv.delivered++;
	return hr == S_OK_;
}

static void on_video(plm_t *plm, plm_frame_t *frame, void *user)
{
	(void)plm; (void)user;
	mv.got = frame;
}

static void pump(void)
{
	if (!mv.open || !mv.running || !mv.connected) return;
	const u32 now = now_ms();
	double dt = (now - mv.last_ms) / 1000.0;
	mv.last_ms = now;
	if (dt > 0.25) dt = 0.25;
	if (!mv.eos_sent) {
		mv.got = NULL;
		plm_decode(mv.plm, dt);
		if (mv.got) deliver(mv.got);
		if (plm_has_ended(mv.plm)) {
			mv.eos_sent = true; mv.eos_ms = now;
			const u32 a[1] = { mv.rend_pin };
			const u32 hr = guest(mv.rend_pin, 14, 1, a);          // IPin::EndOfStream
			(void)hr;
		}
	} else if (!mv.complete_posted && now - mv.eos_ms > 300) {
		xsdk_log_write("dshow: the renderer did not signal completion, posting EC_COMPLETE");
		post_event(1, S_OK_, 0); mv.complete_posted = true;
	}
}

// ---- IMediaEventSink: the renderer reports EC_COMPLETE here ------------------------------------------------------------
static u32 sink_Notify(void)
{
	post_event(ARG(1), ARG(2), ARG(3));
	if (ARG(1) == 1) mv.complete_posted = true;
	return S_OK_;
}

// ---- the source filter and its output pin ------------------------------------------------------------------------------
static u32 filt_FindPin(void)
{
	P(ARG(2), mv.srcpin); P(mv.srcpin + 8, G(mv.srcpin + 8) + 1);
	return S_OK_;
}
static u32 pin_QueryDirection(void) { P(ARG(1), 1); return S_OK_; }                   // PINDIR_OUTPUT
static u32 pin_QueryPinInfo(void)
{
	const u32 info = ARG(1);                                      // PIN_INFO { IBaseFilter *pFilter; PIN_DIRECTION dir; WCHAR name[128]; }
	P(info, mv.srcfilter); P(mv.srcfilter + 8, G(mv.srcfilter + 8) + 1);
	P(info + 4, 1);
	const char *n = "Output";
	for (u32 i = 0; i < 7; i++) { gwg_guest()[info + 8 + 2 * i] = (u8)n[i]; gwg_guest()[info + 9 + 2 * i] = 0; }
	return S_OK_;
}
static u32 pin_ConnectedTo(void)
{
	if (!mv.connected) { P(ARG(1), 0); return 0x80040209u; }       // VFW_E_NOT_CONNECTED
	P(ARG(1), mv.rend_pin); P(mv.rend_pin + 8, G(mv.rend_pin + 8) + 1);
	return S_OK_;
}

// ---- IGraphBuilder -----------------------------------------------------------------------------------------------------
static u32 g_AddFilter(void)
{
	mv.rend = ARG(1);
	{ const u32 r[1] = { mv.rend }; guest(mv.rend, 1, 1, r); }      // the graph's own reference; the game drops its own right after
	const u32 a[3] = { mv.rend, mv.graph, ARG(2) };
	const u32 hr = guest(mv.rend, 13, 3, a);                      // IBaseFilter::JoinFilterGraph
	if (hr != S_OK_) xsdk_log_write("dshow: JoinFilterGraph -> %08X", (unsigned)hr);
	return S_OK_;
}
static u32 g_AddSourceFilter(void)
{
	char path[260]; u32 n = 0;
	for (const u32 s = ARG(1); n < sizeof path - 1; n++) { const u32 c = gwg_get16(s + 2 * n); if (!c) break; path[n] = (char)c; }
	path[n] = 0;
	const char *base = path;
	for (const char *p = path; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
	char name[300]; snprintf(name, sizeof name, "game:\\%s", base);
	FILE *fh = fopen(name, "rb");
	if (!fh) { xsdk_log_write("dshow: cannot open %s (asked for %s)", name, path); return VFW_E_NOT_FOUND; }
	fseek(fh, 0, SEEK_END); mv.file_len = (size_t)ftell(fh); fseek(fh, 0, SEEK_SET);
	mv.file = malloc(mv.file_len);
	if (!mv.file || fread(mv.file, 1, mv.file_len, fh) != mv.file_len) { fclose(fh); free(mv.file); mv.file = NULL; return VFW_E_NOT_FOUND; }
	fclose(fh);
	mv.plm = plm_create_with_memory(mv.file, mv.file_len, 0);
	if (!mv.plm) return VFW_E_NOT_FOUND;
	plm_set_audio_enabled(mv.plm, 0);                           // the game's movies carry no sound
	plm_set_loop(mv.plm, 0);
	plm_set_video_decode_callback(mv.plm, on_video, NULL);
	if (!plm_has_headers(mv.plm)) { xsdk_log_write("dshow: %s has no MPEG headers", name); return VFW_E_NOT_FOUND; }
	mv.w = (u32)plm_get_width(mv.plm); mv.h = (u32)plm_get_height(mv.plm);
	mv.fps = plm_get_framerate(mv.plm);
	mv.pitch = (mv.w * 3 + 3) & ~3u;
	mv.open = true;
	xsdk_log_write("dshow: opened %s, %ux%u at %.2f fps, %u bytes", name, (unsigned)mv.w, (unsigned)mv.h, mv.fps, (unsigned)mv.file_len);
	P(ARG(3), mv.srcfilter); P(mv.srcfilter + 8, G(mv.srcfilter + 8) + 1);
	return S_OK_;
}
static u32 g_Render(void)
{
	if (!mv.open || !mv.rend) return VFW_E_NOT_FOUND;
	static u32 scratch;
	if (!scratch) scratch = gwg_alloc(16);
	{
		const u32 a[3] = { mv.rend, wname_in, scratch };
		P(scratch, 0);
		const u32 hr = guest(mv.rend, 11, 3, a);                  // IBaseFilter::FindPin(L"In")
		mv.rend_pin = G(scratch);
		if (hr != S_OK_ || !mv.rend_pin) return hr ? hr : VFW_E_NOT_FOUND;
	}
	// RGB24 video, the media type DirectShow's decoder would have offered
	mv.mt = gwg_alloc(72 + 88);
	mv.buf = gwg_alloc(mv.pitch * mv.h);
	if (!mv.mt || !mv.buf) return 0x8007000Eu;
	const u32 mt = mv.mt, vih = mv.mt + 72;
	memset(gwg_guest() + mt, 0, 160);
	put_bytes(mt, GUID_VIDEO, 16); put_bytes(mt + 16, GUID_RGB24, 16); put_bytes(mt + 44, GUID_VIDEOINFO, 16);
	P(mt + 32, 1); P(mt + 40, mv.pitch * mv.h); P(mt + 64, 88); P(mt + 68, vih);
	P(vih + 8, mv.w); P(vih + 12, mv.h); P(vih + 24, mv.w); P(vih + 28, mv.h);              // rcSource, rcTarget
	P(vih + 40, (u32)(10000000.0 / (mv.fps > 1 ? mv.fps : 25.0)));                            // AvgTimePerFrame
	P(vih + 48, 40); P(vih + 52, mv.w); P(vih + 56, mv.h);                                    // BITMAPINFOHEADER: bottom-up
	gwg_guest()[vih + 60] = 1; gwg_guest()[vih + 62] = 24; P(vih + 68, mv.pitch * mv.h);
	const u32 a[3] = { mv.rend_pin, mv.srcpin, mt };
	const u32 hr = guest(mv.rend_pin, 4, 3, a);                   // IPin::ReceiveConnection
	if (hr != S_OK_) { xsdk_log_write("dshow: ReceiveConnection -> %08X (%ux%u RGB24)", (unsigned)hr, (unsigned)mv.w, (unsigned)mv.h); return hr; }
	// its IMemInputPin, where frames go
	{
		const u32 iid = gwg_alloc(16);
		put_bytes(iid, GUID_MEMINPUT, 16);
		P(scratch, 0);
		const u32 q[3] = { mv.rend_pin, iid, scratch };
		const u32 qhr = guest(mv.rend_pin, 0, 3, q);              // IUnknown::QueryInterface
		mv.rend_in = G(scratch);
		if (qhr != S_OK_ || !mv.rend_in) return qhr ? qhr : E_NOINTERFACE_;
	}
	mv.connected = true;
	return S_OK_;
}

// ---- IMediaSample: one sample object, its bytes are the frame ---------------------------------------------------------
static u32 smp_GetPointer(void) { P(ARG(1), mv.buf); return S_OK_; }
static u32 smp_GetSize(void) { return mv.pitch * mv.h; }
static u32 smp_GetTime(void) { return VFW_E_SAMPLE_TIME_NOT_SET; }
static u32 smp_IsSyncPoint(void) { return S_OK_; }
static u32 smp_IsPreroll(void) { return S_FALSE_; }
static u32 smp_GetMediaType(void) { P(ARG(1), 0); return S_FALSE_; }
static u32 smp_IsDiscontinuity(void) { return mv.delivered == 0 ? S_OK_ : S_FALSE_; }
static u32 smp_GetMediaTime(void) { return VFW_E_MEDIA_TIME_NOT_SET; }

// ---- IMediaControl -----------------------------------------------------------------------------------------------------
static u32 mc_Run(void)
{
	if (!mv.connected) return S_FALSE_;
	if (!mv.running) {
		const u32 a[3] = { mv.rend, 0, 0 };
		if (mv.fstate == 0) guest(mv.rend, 5, 1, a);               // Pause, as the graph manager does before Run
		const u32 hr = guest(mv.rend, 6, 3, a);                    // Run(0)
		mv.fstate = 2; mv.running = true; mv.last_ms = now_ms();
		if (hr != S_OK_) xsdk_log_write("dshow: Run -> %08X", (unsigned)hr);
	}
	return S_OK_;
}
static u32 mc_Pause(void)
{
	if (mv.connected && mv.fstate == 2) { const u32 a[1] = { mv.rend }; guest(mv.rend, 5, 1, a); mv.fstate = 1; }
	mv.running = false;
	return S_OK_;
}
static u32 mc_Stop(void)
{
	if (mv.connected && mv.fstate) { const u32 a[1] = { mv.rend }; guest(mv.rend, 4, 1, a); mv.fstate = 0; }
	mv.running = false;
	return S_OK_;
}
static u32 mc_GetState(void) { P(ARG(2), mv.fstate); return S_OK_; }

// ---- IMediaPosition ----------------------------------------------------------------------------------------------------
static void rewind_movie(void)
{
	if (mv.connected && (mv.eos_sent || mv.delivered)) {
		const u32 a[7] = { mv.rend_pin, 0, 0, 0xFFFFFFFFu, 0x7FFFFFFFu, 0, 0x3FF00000u };
		guest(mv.rend_pin, 15, 1, a);                              // BeginFlush
		guest(mv.rend_pin, 16, 1, a);                              // EndFlush
		guest(mv.rend_pin, 17, 7, a);                              // NewSegment(0, forever, 1.0)
	}
	plm_rewind(mv.plm);
	mv.eos_sent = false; mv.complete_posted = false; mv.got = NULL; mv.delivered = 0;
	mv.last_ms = now_ms();
}
static void put_double(u32 a, double d) { u64 b; memcpy(&b, &d, 8); P(a, (u32)b); P(a + 4, (u32)(b >> 32)); }
static u32 mp_get_Duration(void) { put_double(ARG(1), mv.plm ? plm_get_duration(mv.plm) : 0.0); return S_OK_; }
static u32 mp_put_CurrentPosition(void)
{
	u64 b = (u64)ARG(1) | (u64)ARG(2) << 32; double t; memcpy(&t, &b, 8);
	if (mv.open && t < 0.001) rewind_movie();
	return S_OK_;
}
static u32 mp_get_CurrentPosition(void) { put_double(ARG(1), mv.plm ? plm_get_time(mv.plm) : 0.0); return S_OK_; }

// ---- IMediaEvent: the game polls this once per frame, so this is where frames are pumped -------------------------------
static u32 me_GetEvent(void)
{
	pump();
	if (!mv.ev_n) return E_ABORT_;
	P(ARG(1), mv.ev[0][0]); P(ARG(2), mv.ev[0][1]); P(ARG(3), mv.ev[0][2]);
	memmove(mv.ev[0], mv.ev[1], (mv.ev_n - 1) * sizeof mv.ev[0]); mv.ev_n--;
	return S_OK_;
}
static u32 me_WaitForCompletion(void)
{
	pump();
	if (mv.complete_posted) { P(ARG(2), 1); return S_OK_; }
	return E_ABORT_;
}

// ---- construction ------------------------------------------------------------------------------------------------------
#define M(n, a, f) { n, a, f }
static const cmethod graph_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release),
	M("AddFilter", 12, g_AddFilter), M("RemoveFilter", 8, c_ok), M("EnumFilters", 8, c_notimpl), M("FindFilterByName", 12, c_notimpl),
	M("ConnectDirect", 16, c_ok), M("Reconnect", 8, c_ok), M("Disconnect", 8, c_ok), M("SetDefaultSyncSource", 4, c_ok),
	M("Connect", 12, c_ok), M("Render", 8, g_Render), M("RenderFile", 12, c_notimpl), M("AddSourceFilter", 16, g_AddSourceFilter),
	M("SetLogFile", 8, c_ok), M("Abort", 4, c_ok), M("ShouldOperationContinue", 4, c_ok),
};
static const cmethod filter_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release),
	M("GetClassID", 8, c_notimpl), M("Stop", 4, c_ok), M("Pause", 4, c_ok), M("Run", 12, c_ok), M("GetState", 12, c_ok),
	M("SetSyncSource", 8, c_ok), M("GetSyncSource", 8, c_ok), M("EnumPins", 8, c_notimpl), M("FindPin", 12, filt_FindPin),
	M("QueryFilterInfo", 8, c_notimpl), M("JoinFilterGraph", 12, c_ok), M("QueryVendorInfo", 8, c_notimpl),
};
static const cmethod pin_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release),
	M("Connect", 16, c_ok), M("ReceiveConnection", 12, c_ok), M("Disconnect", 4, c_ok), M("ConnectedTo", 8, pin_ConnectedTo),
	M("ConnectionMediaType", 8, c_notimpl), M("QueryPinInfo", 8, pin_QueryPinInfo), M("QueryDirection", 8, pin_QueryDirection),
	M("QueryId", 8, c_notimpl), M("QueryAccept", 8, c_ok), M("EnumMediaTypes", 8, c_notimpl), M("QueryInternalConnections", 12, c_notimpl),
	M("EndOfStream", 4, c_ok), M("BeginFlush", 4, c_ok), M("EndFlush", 4, c_ok), M("NewSegment", 28, c_ok),
};
static const cmethod mc_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release),
	M("GetTypeInfoCount", 8, c_notimpl), M("GetTypeInfo", 16, c_notimpl), M("GetIDsOfNames", 24, c_notimpl), M("Invoke", 32, c_notimpl),
	M("Run", 4, mc_Run), M("Pause", 4, mc_Pause), M("Stop", 4, mc_Stop), M("GetState", 12, mc_GetState),
	M("RenderFile", 8, c_notimpl), M("AddSourceFilter", 12, c_notimpl), M("get_FilterCollection", 8, c_notimpl),
	M("get_RegFilterCollection", 8, c_notimpl), M("StopWhenReady", 4, c_ok),
};
static const cmethod mp_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release),
	M("GetTypeInfoCount", 8, c_notimpl), M("GetTypeInfo", 16, c_notimpl), M("GetIDsOfNames", 24, c_notimpl), M("Invoke", 32, c_notimpl),
	M("get_Duration", 8, mp_get_Duration), M("put_CurrentPosition", 12, mp_put_CurrentPosition), M("get_CurrentPosition", 8, mp_get_CurrentPosition),
	M("get_StopTime", 8, c_notimpl), M("put_StopTime", 12, c_ok), M("get_PrerollTime", 8, c_notimpl), M("put_PrerollTime", 12, c_ok),
	M("put_Rate", 12, c_ok), M("get_Rate", 8, c_notimpl), M("CanSeekForward", 8, c_notimpl), M("CanSeekBackward", 8, c_notimpl),
};
static const cmethod me_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release),
	M("GetTypeInfoCount", 8, c_notimpl), M("GetTypeInfo", 16, c_notimpl), M("GetIDsOfNames", 24, c_notimpl), M("Invoke", 32, c_notimpl),
	M("GetEventHandle", 8, c_notimpl), M("GetEvent", 20, me_GetEvent), M("WaitForCompletion", 12, me_WaitForCompletion),
	M("CancelDefaultHandling", 8, c_ok), M("RestoreDefaultHandling", 8, c_ok), M("FreeEventParams", 16, c_ok),
};
static const cmethod sink_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release), M("Notify", 16, sink_Notify),
};
static const cmethod sample_m[] = {
	M("QueryInterface", 12, c_query), M("AddRef", 4, c_addref), M("Release", 4, c_release),
	M("GetPointer", 8, smp_GetPointer), M("GetSize", 4, smp_GetSize), M("GetTime", 12, smp_GetTime), M("SetTime", 12, c_ok),
	M("IsSyncPoint", 4, smp_IsSyncPoint), M("SetSyncPoint", 8, c_ok), M("IsPreroll", 4, smp_IsPreroll), M("SetPreroll", 8, c_ok),
	M("GetActualDataLength", 4, smp_GetSize), M("SetActualDataLength", 8, c_ok), M("GetMediaType", 8, smp_GetMediaType),
	M("SetMediaType", 8, c_ok), M("IsDiscontinuity", 4, smp_IsDiscontinuity), M("SetDiscontinuity", 8, c_ok),
	M("GetMediaTime", 12, smp_GetMediaTime), M("SetMediaTime", 12, c_ok),
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

// CoCreateInstance(CLSID_FilterGraph, ...): the only class served. Anything else is refused, as before.
u32 gwg_dshow_create(u32 clsid, u32 iid, u32 ppv)
{
	if (G(clsid) != 0xE436EBB3u) return REGDB_E_CLASSNOTREG_;
	if (!vt_graph) {
		vt_graph = make_vtable("IGraphBuilder", graph_m, COUNT(graph_m));
		vt_filter = make_vtable("IBaseFilter(source)", filter_m, COUNT(filter_m));
		vt_pin = make_vtable("IPin(source)", pin_m, COUNT(pin_m));
		vt_mc = make_vtable("IMediaControl", mc_m, COUNT(mc_m));
		vt_mp = make_vtable("IMediaPosition", mp_m, COUNT(mp_m));
		vt_me = make_vtable("IMediaEvent", me_m, COUNT(me_m));
		vt_sink = make_vtable("IMediaEventSink", sink_m, COUNT(sink_m));
		vt_sample = make_vtable("IMediaSample", sample_m, COUNT(sample_m));
		wname_in = gwg_alloc(16);
		if (!vt_graph || !vt_filter || !vt_pin || !vt_mc || !vt_mp || !vt_me || !vt_sink || !vt_sample || !wname_in) return 0x8007000Eu;
		gwg_guest()[wname_in] = 'I'; gwg_guest()[wname_in + 1] = 0; gwg_guest()[wname_in + 2] = 'n'; gwg_guest()[wname_in + 3] = 0;
		P(wname_in + 4, 0);
	}
	close_movie();
	mv.graph = new_object(vt_graph); mv.srcfilter = new_object(vt_filter); mv.srcpin = new_object(vt_pin);
	mv.mc = new_object(vt_mc); mv.mp = new_object(vt_mp); mv.me = new_object(vt_me);
	mv.sink = new_object(vt_sink); mv.sample = new_object(vt_sample);
	if (!mv.graph || !mv.srcfilter || !mv.srcpin || !mv.mc || !mv.mp || !mv.me || !mv.sink || !mv.sample) return 0x8007000Eu;
	P(mv.graph + 8, 0);                                            // the caller's reference is the first
	return query(mv.graph, iid, ppv);
}
