/*
 * pcmplay.c - "PCM Player" : standalone BTRON (超漢字 / B-right/V) audio player
 * for the es1371snd "サウンド" driver.
 *
 *   - Plays WAV (and, when minimp3.h is present, MP3) files dropped on the window
 *     as a 仮身, resampled to the driver's 48kHz/16-bit stereo.
 *   - Right-click menu (part Japanese): 終了 / 再生 / 一時停止/解除 / 停止 / 前へ /
 *     次へ / Seek / リピート / ボリューム(0-10). Ctrl shortcuts: ^E quit, ^P play,
 *     ^S stop, ^B prev, ^N next.
 *   - Shows the song title (real-object name, TC), elapsed/total time as MM:SS,
 *     and a self-drawn seek slider (click/drag to jump within the clip).
 *
 * No emulator, no draw lock, no APU: a dedicated task self-paces the feed with
 * dly_tsk() so the driver FIFO stays reliably full.
 *
 * MP3: drop the public-domain single-header decoder minimp3.h
 * (github.com/lieff/minimp3) into this directory and rebuild -- build-pcmplay.sh
 * auto-defines HAVE_MINIMP3 and links it in. Without it, WAV still works and MP3
 * files report "MP3: need minimp3.h".
 *
 * Build: build-pcmplay.sh (brightv toolchain). App name "PCM Player".
 */
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

#include <basic.h>
#include <tcode.h>
#include <tstring.h>
#include <errcode.h>
#include <keycode.h>
#include <btron/dp.h>
#include <btron/hmi.h>
#include <btron/libapp.h>
#include <btron/message.h>
#include <btron/vobj.h>
#include <btron/file.h>
#include <btron/device.h>
#include <btron/proctask.h>
#include <btron/font.h>
#include <btron/event.h>       /* get_etm (ms wall clock) for the 1s display tick */

#ifdef HAVE_MINIMP3
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_STDIO
#include "minimp3.h"
#endif

#ifdef HAVE_MINIZ
#include "miniz.h"                 /* ZIP reader + inflate (MIT). Optional: a ZIP    */
#endif                             /* real-object is decompressed in-memory into     */
                                   /* multiple playlist tracks. build: -DHAVE_MINIZ. */

/* ---- console debug ------------------------------------------------------- */
/* dbg() is now a NO-OP: BTRON console output (_PutString/_PutChar) is slow enough to
 * hitch the GUI/audio, so all diagnostic logging is disabled. Call sites are kept so
 * logging can be re-enabled by restoring the body if needed. */
static void dbg(const char *fmt, ...) { (void)fmt; }

#define WIN_W 380
#define WIN_H 250
#define OUT_RATE  48000
#define MAX_FILE  (24 * 1024 * 1024)   /* cap raw file read */
#define MAX_OUTF  (48000 * 600)        /* cap decoded length: 600s @ 48kHz */

/* ---- launch / window state ---------------------------------------------- */
static W    app_pwid = 0, app_vid = 0;
static LINK app_lnk;                    /* the object opened to launch us (EXECREQ.lnk) */
static LINK app_self;                   /* this app's own file (EXECREQ.self)           */
static int  app_has_lnk = 0;
static RECT app_r = {{64, 64, 64 + WIN_W, 64 + WIN_H}};
static W    win_wid = -1;
static GID  win_gid = -1;
static RECT g_slider_r;                /* seek-slider track rect (GID coords), set by redraw */
static int  g_slider_ok = 0;           /* 1 once g_slider_r is valid (a clip is loaded)      */

/* ---- sound device -------------------------------------------------------- */
typedef W SDPcmCtl;
#define PCMST48K     5
#define PCMFmt16     2
#define PCM_STOP     0
#define DN_SDPCMMODE (-2)
#define DN_SDPCMCTL  (-3)
typedef struct { W samplerate; W datafmt; W stereo; } SDPcmMode;
static TC  SND_DEVNAME[] = { 0x2535, 0x2526, 0x2573, 0x2549, 0 };   /* サウンド */
static W   snd_dd = -1;

/* ---- playback state ------------------------------------------------------ */
/* g_mode: 0 = stopped/paused (silent), 2 = playing a file. (Test tones removed.) */
static int      g_mode = 0;
static int      g_vol_level = 5;            /* 0..10 (menu step); 5 = default 50% */
static int      g_vol = 128;                /* 0..256 (256 = unity) = level*256/10 */
static H       *g_pcm = NULL;               /* decoded 48kHz stereo (interleaved) */
static W        g_pcm_frames = 0, g_pcm_pos = 0;
/* Repeat is a 3-way player-wide setting (NOT reset per track): 全曲 / 単曲 / オフ.
 * Default = REP_ALL (全曲リピート). Held for the whole player instance. */
enum { REP_ALL = 0, REP_ONE, REP_OFF };
static int      g_repeat_mode = REP_ALL;
static char     g_status[48] = "";          /* short ASCII status line             */
static char     g_info[48]   = "";          /* "44100Hz 2ch" once a clip loads     */
static TC       g_title[40];                /* song title = real-object name (TC)  */
static int      g_title_n = 0;

/* ---- playlist (from a cabinet's 仮身/LINK records) ------------------------- */
#ifndef RM_LINK
#define RM_LINK 0x00000001                  /* <tad.h>: LINK-record type mask       */
#endif
#define MAX_TRACKS 128
/* A playlist entry is either a plain 仮身 (TRK_LINK: open its real-object at play
 * time) or one audio entry inside a ZIP real-object (TRK_ZIP). ZIPs can be huge
 * (100MB+), so nothing is held in memory: a TRK_ZIP records only the ZIP 仮身 +
 * the record/offset/entry-index, and the single entry is stream-inflated ("都度
 * アプリ起動時に解凍") straight from the record via a miniz custom-IO callback each
 * time it is played, then freed after decode. */
enum { TRK_LINK = 0, TRK_ZIP };
typedef struct {
	int   kind;
	VLINK link;                              /* the 仮身 (TRK_ZIP: the ZIP 実身)      */
	W     zrec, zoff;                        /* TRK_ZIP: record # + ZIP offset in it   */
	W     zidx;                              /* TRK_ZIP: entry index within the ZIP    */
	char  name[64];                          /* TRK_ZIP display name: entry basename   */
} Track;
static Track    g_playlist[MAX_TRACKS];      /* audio 仮身 / ZIP entries              */
static int      g_pl_n = 0, g_pl_idx = 0;    /* track count / current index          */

/* ---- playlist child window ---------------------------------------------- */
typedef struct { W clo, chi, lo, hi; } SCRL_BAR;   /* update_sbar() argument */
typedef struct { TC s[80]; int n; } PLROW;   /* "N: Title : Artist" per track (TC)   */
static PLROW    g_plrow[MAX_TRACKS];
static int      g_plrow_n = 0;               /* rows built (0 = not built)           */
static W        pl_wid = -1;                 /* playlist subwindow (<0 = closed)     */
static GID      pl_gid = -1;
static RECT     pl_vrect, pl_frect;          /* visible / full content (scroll bars) */
/* last values pushed to update_sbar -- so we only call it when they CHANGE.
 * Re-pushing identical values can make the WM
 * re-emit a display event -> a redraw feedback loop that slows/freezes track
 * advance while the playlist window is open. Reset in playlist_open(). */
static SCRL_BAR g_pl_lastv = { -1, -1, -1, -1 }, g_pl_lasth = { -1, -1, -1, -1 };
#define PL_LINEH     22                      /* row height (px)                      */
#define PL_CONTENT_W 1200                    /* content width (horizontal scroll)    */
#define PL_SLOT      1                       /* window[] slot for the playlist window */
static WINFOREC window[3];                   /* fwd (tentative); real init near evt_loop */

/* ---- display clock ------------------------------------------------------- *
 * The shown elapsed time / seek-bar comes from a REAL-TIME clock, not from
 * g_pcm_pos. g_pcm_pos is the driver-FIFO WRITE position, which advances in
 * bursts (fill the 0.5s ring fast, then wait) -> the seconds display stutters.
 * Anchoring to get_etm at play/seek/resume gives a smooth, exactly-1s/second
 * elapsed value that tracks the audio (both are real-time paced).            */
static UW g_clk_start = 0;                    /* get_etm() ms at the last anchor      */
static W  g_clk_base  = 0;                    /* frame position at that anchor        */
static void clk_set(W base) { g_clk_base = base; get_etm(&g_clk_start); }
static W disp_frames(void) {                  /* current display position (frames)    */
	UW now = 0; W f;
	if (g_mode != 2) return g_clk_base;       /* paused/stopped: frozen               */
	get_etm(&now);
	f = g_clk_base + (W)(((long long)(UW)(now - g_clk_start) * OUT_RATE) / 1000);
	if (f < 0) f = 0;
	if (g_pcm_frames > 0 && f >= g_pcm_frames) f = g_pcm_frames - 1;
	return f;
}

/* Redraw is driven from the background pcm_task (NOT evt_loop's idlefn, which BTRON
 * only calls while GUI events flow -> the display would freeze without mouse motion
 * and then stutter as it catches up). g_draw_sem serialises the pcm_task redraw
 * against the evt_loop-callback redraws. */
static void redraw(void);                     /* fwd */
static ID   g_draw_sem = -1;
static void redraw_locked(void) {
	if (g_draw_sem >= 0) wai_sem(g_draw_sem, T_FOREVER);
	redraw();
	if (g_draw_sem >= 0) sig_sem(g_draw_sem);
}
/* g_load_sem serialises every g_pcm/g_playlist LOAD (which frees+reallocs g_pcm)
 * between the pcm_task auto-advance and the main-task loads (drop / Prev / Next /
 * launch). Lock order is ALWAYS load_lock -> draw_lock, never the reverse. */
static ID   g_load_sem = -1;
static void load_lock(void)   { if (g_load_sem >= 0) wai_sem(g_load_sem, T_FOREVER); }
static void load_unlock(void) { if (g_load_sem >= 0) sig_sem(g_load_sem); }
static int  play_track(int idx);              /* fwd (defined after load_and_play) */
static int  load_target(LINK *L);             /* fwd */
static void playlist_open(void);              /* fwd (playlist child window)        */
static void playlist_close(void);             /* fwd */
static void redraw_playlist(void);            /* fwd */

static void set_vol_level(int lv) {
	if (lv < 0) lv = 0; if (lv > 10) lv = 10;
	g_vol_level = lv;
	g_vol = lv * 256 / 10;                   /* 0->0, 5->128, 10->256 */
}

/* ---- tiny number/string formatters (no stdio on this toolchain) ---------- */
static int ap_str(char *d, int k, const char *s) { while (*s) d[k++] = *s++; return k; }
static int ap_num(char *d, int k, long v) {
	char t[12]; int i = 0; unsigned long u;
	if (v < 0) { d[k++] = '-'; u = (unsigned long)(-v); } else u = (unsigned long)v;
	if (u == 0) { d[k++] = '0'; return k; }
	while (u) { t[i++] = (char)('0' + u % 10); u /= 10; }
	while (i-- > 0) d[k++] = t[i];
	return k;
}
/* append "MM:SS" for a 48kHz frame count (zero-padded) */
static int ap_mmss(char *d, int k, W frames) {
	long secs = (frames > 0) ? frames / OUT_RATE : 0;
	long mm = secs / 60, ss = secs % 60;
	if (mm < 10) d[k++] = '0'; k = ap_num(d, k, mm);
	d[k++] = ':';
	if (ss < 10) d[k++] = '0'; k = ap_num(d, k, ss);
	return k;
}

/* ---- resample arbitrary int16 interleaved PCM to 48kHz stereo into g_pcm --
 * src = interleaved H, src_ch channels, src_rate Hz, src_frames frames.
 * Linear interpolation; 16.16 fractional position. Returns 0 on success. */
static int resample_to_g_pcm(const H *src, W src_frames, int src_ch, UW src_rate)
{
	UW step;
	W out_frames, o, i = 0;
	UW frac = 0;
	H *dst;
	if (src_frames <= 0 || src_ch < 1 || src_rate < 1) return -1;
	step = (UW)(((unsigned long long)src_rate << 16) / OUT_RATE);   /* in-frames/out-frame, 16.16 */
	out_frames = (W)(((unsigned long long)src_frames * OUT_RATE) / src_rate);
	if (out_frames <= 0) return -1;
	if (out_frames > MAX_OUTF) out_frames = MAX_OUTF;
	dst = (H *)malloc((size_t)out_frames * 2 * sizeof(H));
	if (!dst) { dbg("PCMPlayer: resample malloc %d frames failed", (int)out_frames); return -1; }
	for (o = 0; o < out_frames; o++) {
		W i1 = (i + 1 < src_frames) ? i + 1 : i;
		int f = (int)(frac >> 8);                 /* 0..255 */
		int la = src[i * src_ch + 0], lb = src[i1 * src_ch + 0];
		int ra = (src_ch >= 2) ? src[i * src_ch + 1] : la;
		int rb = (src_ch >= 2) ? src[i1 * src_ch + 1] : lb;
		dst[2 * o]     = (H)(la + (((lb - la) * f) >> 8));
		dst[2 * o + 1] = (H)(ra + (((rb - ra) * f) >> 8));
		frac += step;
		i += (W)(frac >> 16);
		frac &= 0xFFFF;
		if (i >= src_frames) { i = src_frames - 1; }
	}
	if (g_pcm) free(g_pcm);
	g_pcm = dst; g_pcm_frames = out_frames; g_pcm_pos = 0;
	{	int k = 0;                                /* "44100Hz 2ch" */
		k = ap_num(g_info, k, (long)src_rate); k = ap_str(g_info, k, "Hz ");
		k = ap_num(g_info, k, src_ch);         k = ap_str(g_info, k, "ch");
		g_info[k] = 0;
	}
	return 0;
}

/* ---- WAV (RIFF/PCM) decode ----------------------------------------------- */
static UW rd_u32(const UB *p) { return (UW)p[0] | ((UW)p[1] << 8) | ((UW)p[2] << 16) | ((UW)p[3] << 24); }
static UH rd_u16(const UB *p) { return (UH)(p[0] | (p[1] << 8)); }

static int decode_wav(const UB *buf, W len)
{
	W pos;
	int ch = 0, bits = 0; UW rate = 0;
	const UB *data = NULL; W dataBytes = 0;
	if (len < 44 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0)
		return -1;
	pos = 12;
	while (pos + 8 <= len) {                       /* walk chunks */
		const UB *id = buf + pos;
		UW sz = rd_u32(buf + pos + 4);
		const UB *body = buf + pos + 8;
		/* Clamp UNSIGNED (a signed compare let a high-bit size skip the clamp and drive
		 * pos negative -> wild read / infinite loop). pos+8<=len already holds. */
		if (sz > (UW)(len - pos - 8)) sz = (UW)(len - pos - 8);
		if (memcmp(id, "fmt ", 4) == 0 && sz >= 16) {
			ch = rd_u16(body + 2); rate = rd_u32(body + 4); bits = rd_u16(body + 14);
		} else if (memcmp(id, "data", 4) == 0) {
			data = body; dataBytes = (W)sz;
		}
		pos += 8 + (W)sz + ((W)sz & 1);            /* chunks are word-aligned */
	}
	if (!data || ch < 1 || rate < 1 || (bits != 8 && bits != 16)) {
		dbg("PCMPlayer: WAV unsupported ch=%d rate=%d bits=%d", ch, (int)rate, bits);
		return -1;
	}
	dbg("PCMPlayer: WAV ch=%d rate=%d bits=%d data=%d", ch, (int)rate, bits, (int)dataBytes);
	{
		W frames = dataBytes / (ch * (bits / 8));
		int r;
		if (bits == 16) {
			r = resample_to_g_pcm((const H *)data, frames, ch, rate);
		} else {                                   /* 8-bit unsigned -> H */
			H *tmp = (H *)malloc((size_t)frames * ch * sizeof(H));
			W k;
			if (!tmp) return -1;
			for (k = 0; k < frames * ch; k++) tmp[k] = (H)(((int)data[k] - 128) << 8);
			r = resample_to_g_pcm(tmp, frames, ch, rate);
			free(tmp);
		}
		return r;
	}
}

/* ---- ID3v2 tag -> "Title : Artist" -------------------------------------- *
 * Parse the ID3v2 tag at the start of an MP3 and set g_title to "曲名 : アーティ
 * スト" from TIT2 (title) + TPE1 (artist). ID3 text is Unicode/Latin, and 超漢字 has
 * no Unicode->TRON conversion, so only ASCII characters are converted (English /
 * romanised tags); non-ASCII (Japanese UTF-16/UTF-8/Latin-1) is skipped and, if the
 * title ends up empty, we leave the filename that set_title_from_fd() already set. */
static unsigned id3_syncsafe(const UB *p) {
	return ((unsigned)(p[0] & 0x7F) << 21) | ((unsigned)(p[1] & 0x7F) << 14)
	     | ((unsigned)(p[2] & 0x7F) << 7)  |  (unsigned)(p[3] & 0x7F);
}
static unsigned id3_be32(const UB *p) {
	return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3];
}
/* one ID3 text frame body (body[0]=encoding) -> ASCII chars into a TC buffer */
static int id3_text_to_tc(const UB *body, W blen, TC *dst, int max) {
	int enc = (blen > 0) ? body[0] : 0, n = 0;
	W i = 1;
	if (enc == 1 || enc == 2) {                 /* UTF-16 (BOM or BE) */
		int be = (enc == 2);
		if (enc == 1 && i + 1 < blen) {
			if (body[i] == 0xFE && body[i+1] == 0xFF) { be = 1; i += 2; }
			else if (body[i] == 0xFF && body[i+1] == 0xFE) { be = 0; i += 2; }
		}
		for (; i + 1 < blen && n < max; i += 2) {
			unsigned u = be ? (((unsigned)body[i] << 8) | body[i+1])
			                : (((unsigned)body[i+1] << 8) | body[i]);
			if (u == 0) break;
			if (u >= 0x20 && u < 0x7F) dst[n++] = _asctotc[u];   /* ASCII only */
		}
	} else {                                    /* Latin-1 (0) or UTF-8 (3): ASCII bytes */
		for (; i < blen && n < max; i++) {
			UB c = body[i];
			if (c == 0) break;
			if (c >= 0x20 && c < 0x7F) dst[n++] = _asctotc[c];
		}
	}
	return n;
}
/* parse ID3v2.3/2.4 -> title[] (tn) and artist[] (an) as TC (ASCII only) */
static void id3_extract(const UB *buf, W len, TC *title, int *tn, TC *artist, int *an) {
	unsigned tagsize;
	W pos, end;
	int ver;
	*tn = 0; *an = 0;
	if (len < 10 || memcmp(buf, "ID3", 3) != 0) return;
	ver = buf[3];
	if (ver != 3 && ver != 4) return;           /* ID3v2.3 / v2.4 (4-char frames) */
	tagsize = id3_syncsafe(buf + 6);
	end = (W)(10 + tagsize);
	if (end > len) end = len;
	pos = 10;
	while (pos + 10 <= end) {
		const UB *fid = buf + pos;
		unsigned fsize = (ver >= 4) ? id3_syncsafe(buf + pos + 4) : id3_be32(buf + pos + 4);
		if (fid[0] == 0) break;                 /* padding */
		if (fsize == 0 || pos + 10 + (W)fsize > end) break;
		if (memcmp(fid, "TIT2", 4) == 0 && *tn == 0)
			*tn = id3_text_to_tc(buf + pos + 10, (W)fsize, title, 39);
		else if (memcmp(fid, "TPE1", 4) == 0 && *an == 0)
			*an = id3_text_to_tc(buf + pos + 10, (W)fsize, artist, 39);
		pos += 10 + (W)fsize;
	}
}
/* format "Title : Artist" (or just "Title") into dst; returns the TC length */
static int tc_join_ta(TC *dst, int max, const TC *title, int tn, const TC *artist, int an) {
	int i, k = 0;
	for (i = 0; i < tn && k < max - 1; i++) dst[k++] = title[i];
	if (an > 0 && k < max - 4) {
		dst[k++] = _asctotc[' ']; dst[k++] = _asctotc[':']; dst[k++] = _asctotc[' '];
		for (i = 0; i < an && k < max - 1; i++) dst[k++] = artist[i];
	}
	return k;
}
static void id3_set_title(const UB *buf, W len) {
	TC title[40], artist[40]; int tn, an;
	id3_extract(buf, len, title, &tn, artist, &an);
	if (tn > 0) {                               /* override the filename with "Title : Artist" */
		g_title_n = tc_join_ta(g_title, 40, title, tn, artist, an);
		g_title[g_title_n] = TNULL;
	}
}

/* ---- MP3 decode (optional, needs minimp3.h) ------------------------------ */
static int decode_mp3(const UB *buf, W len)
{
#ifdef HAVE_MINIMP3
	mp3dec_t dec;
	mp3dec_frame_info_t info;
	static short pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
	H *acc = NULL; W acc_frames = 0, acc_cap = 0;
	W off = 0; int ch = 0; UW rate = 0; int r;
	mp3dec_init(&dec);
	while (off < len) {
		int samples = mp3dec_decode_frame(&dec, buf + off, (int)(len - off), pcm, &info);
		if (info.frame_bytes <= 0) break;
		off += info.frame_bytes;
		if (samples > 0) {
			ch = info.channels; rate = (UW)info.hz;
			if (acc_frames + samples > acc_cap) {
				W ncap = (acc_cap ? acc_cap * 2 : 48000) + samples;
				H *na = (H *)realloc(acc, (size_t)ncap * 2 * sizeof(H));
				if (!na) { free(acc); return -1; }
				acc = na; acc_cap = ncap;
			}
			memcpy(acc + acc_frames * (ch ? ch : 2), pcm, (size_t)samples * (ch ? ch : 2) * sizeof(H));
			acc_frames += samples;
			if (acc_frames > MAX_OUTF) break;       /* cap */
		}
	}
	if (!acc || ch < 1 || rate < 1) { if (acc) free(acc); return -1; }
	dbg("PCMPlayer: MP3 ch=%d rate=%d frames=%d", ch, (int)rate, (int)acc_frames);
	r = resample_to_g_pcm(acc, acc_frames, ch, rate);
	free(acc);
	return r;
#else
	(void)buf; (void)len;
	dbg("PCMPlayer: MP3 needs minimp3.h (rebuild with it present)");
	strcpy(g_status, "MP3: need minimp3.h");
	return -1;
#endif
}

/* detect + decode a dropped audio blob into g_pcm; returns 0 on success */
static int decode_audio(const UB *buf, W len)
{
	if (len >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WAVE", 4) == 0)
		return decode_wav(buf, len);
	/* MP3: "ID3" tag or an MPEG audio frame sync (0xFF 0xEx/0xFx) near the start */
	if (len >= 4) {
		W i;
		if (memcmp(buf, "ID3", 3) == 0) { id3_set_title(buf, len); return decode_mp3(buf, len); }
		for (i = 0; i < len - 1 && i < 4096; i++)
			if (buf[i] == 0xFF && (buf[i + 1] & 0xE0) == 0xE0) return decode_mp3(buf + i, len - i);
	}
	dbg("PCMPlayer: unrecognised audio (not WAV/MP3)");
	return -1;
}

/* ---- sound device -------------------------------------------------------- */
static int sound_open(void) {
	SDPcmMode m; W a;
	if (snd_dd >= 0) return 0;
	snd_dd = opn_dev(SND_DEVNAME, D_UPDATE, NULL);
	if (snd_dd < 0) { dbg("PCMPlayer: opn_dev failed %d", (int)snd_dd); return -1; }
	m.samplerate = PCMST48K; m.datafmt = PCMFmt16; m.stereo = 1;
	wri_dev(snd_dd, DN_SDPCMMODE, (B *)&m, sizeof(m), &a, NULL);
	return 0;
}
static void sound_close(void) {
	W a; SDPcmCtl s = PCM_STOP;
	if (snd_dd < 0) return;
	wri_dev(snd_dd, DN_SDPCMCTL, (B *)&s, sizeof(s), &a, NULL);
	cls_dev(snd_dd, 0, NULL);
	snd_dd = -1;
}

/* ---- background tasks ---------------------------------------------------- *
 * Two SEPARATE tasks so that a blocking GUI operation (the right-click menu,
 * b_msel_men, blocks until dismissed) cannot stall the audio:
 *   feed_task -- ONLY writes PCM to the driver. Does NO GUI and NO decode, so it
 *                NEVER blocks -> audio keeps playing while a menu is up.
 *   disp_task -- the periodic time/seek redraw AND the (heavy) track auto-advance.
 *                These use the GUI, so they may block while the menu is up; that
 *                just freezes the display briefly -- the audio is unaffected.  */
static int g_run = 0;
static W   g_feed_tid = -1, g_disp_tid = -1;
static volatile int g_feed_stopped = 0, g_disp_stopped = 0;  /* each task's exit ack */
static volatile int g_advance = 0;           /* feed_task -> disp_task: load next track */
static volatile int g_adv_idx = 0;

static void feed_task(W arg) {
	static H st[1024];   /* 512 stereo frames */
	W a;
	(void)arg;
	while (g_run) {
		if (snd_dd < 0 || g_mode != 2 || !g_pcm || g_pcm_frames <= 0) { dly_tsk(20); continue; }
		{
			/* Snapshot g_pcm_pos ONCE (a seek from another task could move it between
			 * computing `chunk` and `src`, else -> read past g_pcm). */
			W pos = g_pcm_pos;
			W avail = g_pcm_frames - pos;
			W chunk = (avail > 512) ? 512 : avail;
			H *src;
			if (chunk <= 0) {                       /* end of clip */
				int nxt = -1;
				if (g_repeat_mode == REP_ONE) { g_pcm_pos = 0; clk_set(0); continue; }  /* 単曲 */
				if (g_pl_idx + 1 < g_pl_n) nxt = g_pl_idx + 1;          /* more tracks */
				else if (g_repeat_mode == REP_ALL) {                    /* 全曲: wrap */
					if (g_pl_n > 1) nxt = 0;
					else { g_pcm_pos = 0; clk_set(0); continue; }       /* single track: loop */
				}
				/* signal disp_task to do the heavy decode -- NOT here (no GUI/decode
				 * on the audio path). REP_OFF at the end just stops. */
				if (nxt >= 0) { g_adv_idx = nxt; g_advance = 1; g_mode = 0; continue; }
				g_mode = 0; strcpy(g_status, "Stopped (end)"); continue;
			}
			src = g_pcm + pos * 2;
			if (g_vol < 256) {                      /* scale into st[] */
				int j; for (j = 0; j < chunk * 2; j++) st[j] = (H)((src[j] * g_vol) >> 8);
				src = st;
			}
			if (wri_dev(snd_dd, 0, (B *)src, chunk * 4, &a, NULL) < 0) { dly_tsk(20); continue; }
			g_pcm_pos = pos + (W)(a / 4);            /* advance from the same snapshot */
			if ((int)a < chunk * 4) dly_tsk(8);     /* FIFO full: pace */
		}
	}
	/* Free THIS task's es1371 mixer channel with a MATCHING taskid. The driver keys
	 * channels by the writing task (feed_task is the sole PCM writer); main's
	 * sound_close() sends PCM_STOP + close from a different taskid the driver cannot
	 * match. Without this, whenever another app keeps the サウンド device open (so the
	 * driver's last-close reap does not fire), each run leaks one of the 4 mixer
	 * channels -> system audio dies after a few runs. Harmless if never opened. */
	if (snd_dd >= 0) {
		W a; SDPcmCtl s = PCM_STOP;
		wri_dev(snd_dd, DN_SDPCMCTL, (B *)&s, sizeof(s), &a, NULL);
	}
	g_feed_stopped = 1;
	ext_tsk();
}

static void disp_task(W arg) {
	static W last_sec = -1;
	(void)arg;
	while (g_run) {
		if (g_advance) {                            /* a track finished -> load the next  */
			g_advance = 0;                          /* (heavy: here, off the audio path;  */
			load_lock();                            /*  serialise vs drop / Prev / Next)  */
			(void)play_track(g_adv_idx);
			load_unlock();
			last_sec = -1;
			continue;
		}
		/* redraw once per whole DISPLAY second (real-time clock -> smooth 1s ticks,
		 * independent of GUI events / the bursty FIFO write position). */
		if (g_mode == 2 && g_pcm) {
			W cur = disp_frames() / OUT_RATE;
			if (cur != last_sec) { last_sec = cur; redraw_locked(); }
		} else {
			last_sec = -1;
		}
		dly_tsk(100);
	}
	g_disp_stopped = 1;
	ext_tsk();
}
static void start_task(void) {
	P_STATE ps; W r; int pri;
	if (prc_sts(0, &ps, NULL) < 0) ps.priority = 8;
	pri = (int)ps.priority + 1;
	g_feed_stopped = g_disp_stopped = 0;
	g_run = 1;
	r = cre_tsk(feed_task, pri, 1);            /* audio: higher priority than disp */
	if (r < 0) { dbg("PCMPlayer: feed cre_tsk=%d", (int)r); g_run = 0; return; }
	g_feed_tid = (W)r;
	r = cre_tsk(disp_task, pri + 1, 1);        /* display/advance: lower priority   */
	if (r < 0) { dbg("PCMPlayer: disp cre_tsk=%d", (int)r); } else g_disp_tid = (W)r;
}
static void stop_task(void) {
	int i;
	g_run = 0;
	/* Wait for each task's OWN exit ack (set just before ext_tsk, after feed_task
	 * runs its PCM_STOP cleanup) instead of a blind sleep + ter_tsk. ter_tsk on a
	 * task mid-tick would (a) kill feed_task inside wri_dev -> the es1371 channel is
	 * stranded mid-DMA (channel leak + VMware "VMDB エラー -14"), or (b) kill disp_task
	 * while it holds load/draw_lock -> a stuck semaphore. ~2s covers any straggler
	 * (a decode in play_track); ter_tsk stays only a last resort. */
	for (i = 0; i < 100 && !(g_feed_stopped &&
	            (g_disp_tid < 0 || g_disp_stopped)); i++)
		dly_tsk(20);
	if (g_feed_tid >= 0) { if (!g_feed_stopped) ter_tsk(g_feed_tid); g_feed_tid = -1; }
	if (g_disp_tid >= 0) { if (!g_disp_stopped) ter_tsk(g_disp_tid); g_disp_tid = -1; }
}

/* ---- read a dropped 仮身's real-object, find audio, decode --------------- */
static int read_record(W fd, W recno, UB **out, W *outlen) {
	W rn, total = 0, rtype, ofs; UH sub; UB *buf;
	if (see_rec(fd, recno, 1, &rn) < 0) return -1;
	rtype = rea_rec(fd, 0, NULL, 0, &total, &sub);
	if (rtype < 0 || total <= 0 || total > MAX_FILE) return -1;
	buf = (UB *)malloc((size_t)total);
	if (!buf) return -1;
	ofs = 0;
	while (ofs < total) {
		W remain, chunk = total - ofs;
		if (chunk > 32768) chunk = 32768;
		rtype = rea_rec(fd, ofs, (B *)(buf + ofs), chunk, &remain, &sub);
		if (rtype < 0) { free(buf); return -1; }
		{ W got = (remain > chunk) ? chunk : remain; if (got <= 0) break; ofs += got; }
	}
	*out = buf; *outlen = ofs;
	return 0;
}
/* read up to `max` bytes of record `recno` (enough for an ID3 tag; avoids reading a
 * whole multi-MB audio record just to get the tag). Returns bytes read, <0 on error. */
static W read_record_head(W fd, W recno, UB *buf, W max) {
	W rn, got = 0; UH sub;
	if (see_rec(fd, recno, 1, &rn) < 0) return -1;
	if (rea_rec(fd, 0, (B *)buf, max, &got, &sub) < 0) return -1;
	return (got > max) ? max : got;
}
/* scan records for an audio blob and decode the first that decodes. decode_audio
 * detects WAV/MP3 itself (and scans up to 4KB for an MPEG frame sync), so we hand
 * it EVERY sizable record instead of pre-filtering on a magic at offset 0 -- a
 * 超漢字 real-object may store the raw file behind a small record preamble, which
 * the strict offset-0 test would miss. Non-audio records just decode to -1. */
static int load_audio_from_fd(W fd) {
	W rec;
	for (rec = 0; rec < 64; rec++) {
		UB *buf = NULL; W len = 0;
		if (read_record(fd, rec, &buf, &len) != 0) continue;
		dbg("PCMPlayer: rec %d len=%d b0=%d b1=%d b2=%d b3=%d",
		    (int)rec, (int)len, len > 0 ? buf[0] : -1, len > 1 ? buf[1] : -1,
		    len > 2 ? buf[2] : -1, len > 3 ? buf[3] : -1);
		if (len >= 128) {
			int r = decode_audio(buf, len);
			free(buf);
			if (r == 0) return 0;
		} else {
			free(buf);
		}
	}
	return -1;
}

/* song title = the dropped real-object's name (TC), read from the open fd.
 * b_ofl_sts returns the object name in TC, so a Japanese title displays with no
 * conversion / garbling. */
static void set_title_from_fd(W fd) {
	TC nm[64]; F_STATE st; F_LOCATE lo; W r; int i;
	g_title_n = 0; g_title[0] = TNULL;
	memset(nm, 0, sizeof nm);
	r = b_ofl_sts(fd, nm, &st, &lo);
	if (r < 0) { dbg("PCMPlayer: ofl_sts=%d", (int)r); return; }
	for (i = 0; i < 39 && nm[i] != TNULL; i++) g_title[i] = nm[i];
	g_title[i] = TNULL; g_title_n = i;
}

/* ---- window draw --------------------------------------------------------- */
static PAT bgpat = { { 0, 16, 16, 0x10000000u, 0x10000000u, FILL100 } };
static void draw_text(GID gid, int x, int y, COLOR fg, const char *s) {
	FSSPEC fs; TC tc[64]; int n = 0;
	while (s[n] && n < 63) { tc[n] = _asctotc[(unsigned char)s[n]]; n++; }
	memset(&fs, 0, sizeof(fs));
	fs.name[0] = 0; fs.fclass = FTC_DEFAULT;
	fs.attr = FT_PROP | FT_BASELINE_NORMAL; fs.size.h = 16; fs.size.v = 16;
	b_gset_fon(gid, &fs);
	b_gset_chc(gid, fg, (COLOR)0x10000000u);
	b_gdra_stp(gid, (W)x, (W)y, tc, (W)n, G_STORE);
}
/* draw an already-TC string (e.g. the song title) directly -- no _asctotc, so
 * multibyte / Japanese titles render correctly (this is the 文字化け fix). */
static void draw_tc(GID gid, int x, int y, COLOR fg, const TC *tc, int n) {
	FSSPEC fs;
	if (n <= 0) return;
	memset(&fs, 0, sizeof(fs));
	fs.name[0] = 0; fs.fclass = FTC_DEFAULT;
	fs.attr = FT_PROP | FT_BASELINE_NORMAL; fs.size.h = 16; fs.size.v = 16;
	b_gset_fon(gid, &fs);
	b_gset_chc(gid, fg, (COLOR)0x10000000u);
	b_gdra_stp(gid, (W)x, (W)y, (TC *)tc, (W)n, G_STORE);
}

static void draw_slider(RECT *fra);    /* fwd (defined after redraw) */

static void redraw(void) {
	RECT fra, bg; PAT p; int x, top;
	if (win_wid < 0) return;
	win_gid = wget_gid(win_wid);
	if (b_gget_fra(win_gid, &fra) < 0) {
		fra.c.left = 0; fra.c.top = 0; fra.c.right = WIN_W; fra.c.bottom = WIN_H;
	}
	b_gset_fra(win_gid, fra); b_gset_vis(win_gid, fra);
	bg = fra;
	memset(&p, 0, sizeof(p));
	p.spat.kind = 0; p.spat.hsize = 16; p.spat.vsize = 16;
	p.spat.fgcol = p.spat.bgcol = (COLOR)0x10000000u; p.spat.mask = FILL100;
	b_gfil_rec(win_gid, bg, &p, (DEG)0, G_STORE);

	x = (int)fra.c.left + 12; top = (int)fra.c.top;
	draw_text(win_gid, x, top + 24, (COLOR)0x1000FF00u, "PCM Player");

	if (g_pcm && g_pcm_frames > 0) {
		char ln[64]; int k;
		/* song title (TC) */
		if (g_title_n > 0)
			draw_tc(win_gid, x, top + 50, (COLOR)0x10FFFF00u, g_title, g_title_n);
		else
			draw_text(win_gid, x, top + 50, (COLOR)0x10FFFF00u, "(untitled)");
		/* MM:SS / MM:SS  [track N/M] -- elapsed from the smooth display clock */
		k = ap_mmss(ln, 0, disp_frames());   k = ap_str(ln, k, " / ");
		k = ap_mmss(ln, k, g_pcm_frames);
		if (g_pl_n > 1) {                                /* playlist position */
			k = ap_str(ln, k, "   ["); k = ap_num(ln, k, g_pl_idx + 1);
			k = ap_str(ln, k, "/");    k = ap_num(ln, k, g_pl_n); ln[k++] = ']';
		}
		ln[k] = 0;
		draw_text(win_gid, x, top + 76, (COLOR)0x10C0FFC0u, ln);
		/* rate/ch + status */
		k = ap_str(ln, 0, g_info);  k = ap_str(ln, k, "   ");
		k = ap_str(ln, k, g_status); ln[k] = 0;
		draw_text(win_gid, x, top + 100, (COLOR)0x1080C0FFu, ln);
	} else {
		draw_text(win_gid, x, top + 50, (COLOR)0x10808080u, "drop a WAV/MP3 file here");
		if (g_status[0]) draw_text(win_gid, x, top + 76, (COLOR)0x10FFFF00u, g_status);
	}
	{	char ln[64]; int k;
		k = ap_str(ln, 0, snd_dd < 0 ? "device: NOT OPEN   " : "device: open   ");
		k = ap_str(ln, k, g_repeat_mode == REP_ALL ? "repeat:All   " :
		                  g_repeat_mode == REP_ONE ? "repeat:One   " : "repeat:Off   ");
		k = ap_str(ln, k, "vol:"); k = ap_num(ln, k, g_vol_level * 10); ln[k++] = '%'; ln[k] = 0;
		draw_text(win_gid, x, top + 124, (COLOR)0x10A0A0A0u, ln);
	}
	draw_slider(&fra);
}

/* ---- seek slider (self-drawn; clicked via cb_pres) -----------------------
 * The BTRON VL_PARTS part did not render, so the slider is drawn by hand: a track
 * with an elapsed fill and a knob at the current position. g_slider_r (a slightly
 * taller hit rect, in GID coords) is published for cb_pres, which maps the press
 * to GID coords with b_gcnv_rel and seeks by x-fraction. */
static void fill_rect(GID gid, int l, int t, int r, int b, COLOR c) {
	RECT rc; PAT p;
	if (r <= l || b <= t) return;
	rc.c.left = l; rc.c.top = t; rc.c.right = r; rc.c.bottom = b;
	memset(&p, 0, sizeof(p));
	p.spat.kind = 0; p.spat.hsize = 16; p.spat.vsize = 16;
	p.spat.fgcol = p.spat.bgcol = c; p.spat.mask = FILL100;
	b_gfil_rec(gid, rc, &p, (DEG)0, G_STORE);
}
static void draw_slider(RECT *fra) {
	int l = (int)fra->c.left + 12, r = (int)fra->c.right - 12;
	int t = (int)fra->c.bottom - 32, b = t + 10;    /* 10px-tall track near the bottom */
	int trackw = r - l, kx;
	g_slider_ok = (g_pcm && g_pcm_frames > 0 && trackw > 8);
	g_slider_r.c.left = l; g_slider_r.c.right = r;
	g_slider_r.c.top = t - 6; g_slider_r.c.bottom = b + 6;   /* generous vertical hit area */
	if (!g_slider_ok) return;
	fill_rect(win_gid, l, t, r, b, (COLOR)0x10404048u);                 /* track (dark)   */
	kx = l + (int)(((long long)disp_frames() * trackw) / g_pcm_frames);
	if (kx < l) kx = l;
	if (kx > r) kx = r;
	fill_rect(win_gid, l, t, kx, b, (COLOR)0x104080FFu);                /* elapsed (blue) */
	fill_rect(win_gid, kx - 3, t - 4, kx + 3, b + 4, (COLOR)0x10FFFFFFu); /* knob (white) */
}

/* ---- menu ---------------------------------------------------------------- */
extern WEVENT wevt;
enum { MT_QUIT = 0, MT_PLAY, MT_PAUSE, MT_STOP, MT_PREV, MT_NEXT, MT_SEEK, MT_REPEAT, MT_PLAYLIST, MT_VOL, MT_NCAT };
static int g_paste_pending = 0;

/* Japanese menu labels (TC = TRON code, JIS X 0208; generated from EUC-JP by
 * stripping the high bits: TC = (b1&0x7F)<<8 | (b2&0x7F), cf. SND_DEVNAME). */
static const TC jp_quit  [] = { 0x3D2A, 0x4E3B, 0 };                          /* 終了 */
static const TC jp_play  [] = { 0x3A46, 0x4038, 0 };                          /* 再生 */
static const TC jp_pause1[] = { 0x306C, 0x3B7E, 0x4464, 0x3B5F, 0 };          /* 一時停止 */
static const TC jp_pause2[] = { 0x3272, 0x3D7C, 0 };                          /* 解除 */
static const TC jp_stop  [] = { 0x4464, 0x3B5F, 0 };                          /* 停止 */
static const TC jp_prev  [] = { 0x4130, 0x2458, 0 };                          /* 前へ */
static const TC jp_next  [] = { 0x3C21, 0x2458, 0 };                          /* 次へ */
static const TC jp_repeat[] = { 0x256A, 0x2554, 0x213C, 0x2548, 0 };          /* リピート */
static const TC jp_all   [] = { 0x4134, 0x364A, 0 };                          /* 全曲 */
static const TC jp_one   [] = { 0x306C, 0x364A, 0 };                          /* 一曲 */
static const TC jp_off   [] = { 0x252A, 0x2555, 0 };                          /* オフ */
static const TC jp_vol   [] = { 0x255C, 0x256A, 0x2565, 0x213C, 0x2560, 0 };  /* ボリューム */

/* append ASCII (via _asctotc) / a TC string at k; return new k (no MC_STR). */
static int app_ascii(TC *tc, int k, const char *s) {
	int j; for (j = 0; s[j]; j++) tc[k++] = _asctotc[(unsigned char)s[j]]; return k;
}
static int app_tc(TC *tc, int k, const TC *s) {
	int j; for (j = 0; s[j]; j++) tc[k++] = s[j]; return k;
}
/* start a menu item: MC_STR then ASCII / TC text. return new k. */
static int put_item(TC *tc, int k, const char *s)  { tc[k++] = MC_STR; return app_ascii(tc, k, s); }
static int put_item_tc(TC *tc, int k, const TC *s) { tc[k++] = MC_STR; return app_tc(tc, k, s); }

/* menu actions shared by do_menu() and the Ctrl-key shortcuts in cb_key(). */
static void act_play(void) {
	if (g_pcm) { g_pcm_pos = 0; g_mode = 2; clk_set(0); strcpy(g_status, "Playing"); sound_open(); }
}
static void act_stop(void) {
	g_mode = 0; g_pcm_pos = 0; clk_set(0); strcpy(g_status, "Stopped");
}

/* ---- persistent context menu --------------------------------------------
 * ONE menu, reused for the right-click popup (msel_men) AND keyboard command
 * keys (mfnd_key over MC_KEY1 items). The accelerator items carry a leading
 * full-width key char (Ｅ/Ｐ/Ｓ/Ｂ/Ｎ) the OS both DISPLAYS and matches against
 * ES_CMD + the letter — replacing the old "^X" text hints + manual control-code
 * / ES_CMD-letter conversion. Dynamic labels (repeat/vol/playlist) + inact are
 * refreshed per popup via mset_itm. */
#ifndef MC_KEY1
#define MC_KEY1  0x1010
#endif
static MNID     g_menu_id = -1;
static TC       g_tcbuf[MT_NCAT][96];
static MENUITEM g_items[MT_NCAT + 2];

/* accelerator item: MC_KEY1 + full-width key char, then the TC label. */
static int put_item_key(TC *tc, int k, TC key, const TC *s) {
	tc[k++] = MC_KEY1; tc[k++] = key; return app_tc(tc, k, s);
}

/* (re)build every item label + inact/select from the current player state. */
static void pcm_menu_fill(void) {
	int i, k;
	k = put_item_key(g_tcbuf[MT_QUIT], 0, 0x2345 /*Ｅ*/, jp_quit); g_tcbuf[MT_QUIT][k] = 0;
	k = put_item_key(g_tcbuf[MT_PLAY], 0, 0x2350 /*Ｐ*/, jp_play); g_tcbuf[MT_PLAY][k] = 0;
	k = put_item_tc(g_tcbuf[MT_PAUSE], 0, jp_pause1); k = app_ascii(g_tcbuf[MT_PAUSE], k, "/");
	k = app_tc(g_tcbuf[MT_PAUSE], k, jp_pause2); g_tcbuf[MT_PAUSE][k] = 0;
	k = put_item_key(g_tcbuf[MT_STOP], 0, 0x2353 /*Ｓ*/, jp_stop); g_tcbuf[MT_STOP][k] = 0;
	k = put_item_key(g_tcbuf[MT_PREV], 0, 0x2342 /*Ｂ*/, jp_prev); g_tcbuf[MT_PREV][k] = 0;
	k = put_item_key(g_tcbuf[MT_NEXT], 0, 0x234E /*Ｎ*/, jp_next); g_tcbuf[MT_NEXT][k] = 0;
	k = put_item(g_tcbuf[MT_SEEK], 0, "Seek");
	k = put_item(g_tcbuf[MT_SEEK], k, "Restart");
	k = put_item(g_tcbuf[MT_SEEK], k, "Back 5s");
	k = put_item(g_tcbuf[MT_SEEK], k, "Fwd 5s"); g_tcbuf[MT_SEEK][k] = 0;
	{	const TC *cur = (g_repeat_mode == REP_ALL) ? jp_all :
		                (g_repeat_mode == REP_ONE) ? jp_one : jp_off;
		k = put_item_tc(g_tcbuf[MT_REPEAT], 0, jp_repeat);
		k = app_ascii(g_tcbuf[MT_REPEAT], k, ": ");    k = app_tc(g_tcbuf[MT_REPEAT], k, cur);
		k = app_ascii(g_tcbuf[MT_REPEAT], k, " (");    k = app_tc(g_tcbuf[MT_REPEAT], k, jp_all);
		k = app_ascii(g_tcbuf[MT_REPEAT], k, "/");     k = app_tc(g_tcbuf[MT_REPEAT], k, jp_one);
		k = app_ascii(g_tcbuf[MT_REPEAT], k, "/");     k = app_tc(g_tcbuf[MT_REPEAT], k, jp_off);
		k = app_ascii(g_tcbuf[MT_REPEAT], k, ")");
	}
	g_tcbuf[MT_REPEAT][k] = 0;
	k = put_item(g_tcbuf[MT_PLAYLIST], 0, pl_wid >= 0 ? "Playlist (close)" : "Playlist");
	g_tcbuf[MT_PLAYLIST][k] = 0;
	k = put_item_tc(g_tcbuf[MT_VOL], 0, jp_vol);
	{	int lv;
		for (lv = 10; lv >= 0; lv--) {
			char lab[8]; int j = 0;
			if (lv == g_vol_level) lab[j++] = '>';
			if (lv == 10) { lab[j++] = '1'; lab[j++] = '0'; }
			else          { lab[j++] = (char)('0' + lv); }
			lab[j] = 0;
			k = put_item(g_tcbuf[MT_VOL], k, lab);
		}
	}
	g_tcbuf[MT_VOL][k] = 0;

	for (i = 0; i < MT_NCAT; i++) {
		g_items[i].inact = 0; g_items[i].select = 0; g_items[i].desc = 0; g_items[i].dnum = 0;
		g_items[i].ptr = g_tcbuf[i];
	}
	g_items[MT_PLAY].inact  = (g_pcm == NULL);
	g_items[MT_PAUSE].inact = (g_pcm == NULL);
	g_items[MT_STOP].inact  = (g_pcm == NULL);
	g_items[MT_SEEK].inact  = (g_pcm == NULL);
	g_items[MT_PREV].inact  = (g_pl_idx <= 0);
	g_items[MT_NEXT].inact  = (g_pl_idx + 1 >= g_pl_n);
}

static void pcm_menu_build(void) {
	MENUDISP disp;
	if (g_menu_id >= 0) return;
	pcm_menu_fill();
	g_items[MT_NCAT].inact = 0; g_items[MT_NCAT].select = 0; g_items[MT_NCAT].desc = 0;
	g_items[MT_NCAT].dnum = 0; g_items[MT_NCAT].ptr = NULL;
	g_items[MT_NCAT + 1] = g_items[MT_NCAT];
	memset(&disp, 0, sizeof(disp));
	b_mchg_dsp(&disp, 0);
	g_menu_id = b_mcre_men((W)(MT_NCAT + 2), g_items, &disp);
}

/* Dispatch a decoded (parent,child). Returns 1 to end evt_loop (終了). */
static W pcm_menu_act(int parent, int child) {
	switch (parent) {
	case MT_QUIT:   return 1;
	case MT_PLAY:   act_play(); break;
	case MT_PAUSE:
		if (g_pcm) {
			if (g_mode == 2) { g_clk_base = disp_frames(); g_mode = 0; strcpy(g_status, "Paused"); }
			else { g_mode = 2; clk_set(g_clk_base); strcpy(g_status, "Playing"); sound_open(); }
		}
		break;
	case MT_STOP:   act_stop(); break;
	case MT_PREV:   load_lock(); (void)play_track(g_pl_idx - 1); load_unlock(); break;
	case MT_NEXT:   load_lock(); (void)play_track(g_pl_idx + 1); load_unlock(); break;
	case MT_SEEK:
		if (g_pcm && g_pcm_frames > 0) {
			W cur = disp_frames(), np = cur;
			if (child == 1) np = 0;
			else if (child == 2) np = (cur > 5 * OUT_RATE) ? cur - 5 * OUT_RATE : 0;
			else if (child == 3) { np = cur + 5 * OUT_RATE;
				if (np >= g_pcm_frames) np = g_pcm_frames - 1; }
			g_pcm_pos = np; clk_set(np);
		}
		break;
	case MT_REPEAT: g_repeat_mode = (g_repeat_mode + 1) % 3; break;
	case MT_PLAYLIST:
		if (pl_wid >= 0) playlist_close(); else playlist_open();
		break;
	case MT_VOL:
		if (child >= 1 && child <= 11) set_vol_level(11 - child);
		break;
	default: break;
	}
	redraw_locked();
	return 0;
}

static W do_menu(void) {
	PNT pos = wevt.e.pos;
	W sel, parent, child;
	int i;
	pcm_menu_build();
	if (g_menu_id < 0) return 0;
	pcm_menu_fill();                                 /* refresh dynamic labels + inact */
	for (i = 0; i < MT_NCAT; i++) b_mset_itm(g_menu_id, (W)i, &g_items[i]);
	b_wget_dmn(&g_items[MT_NCAT].ptr);
	b_mset_itm(g_menu_id, (W)MT_NCAT, &g_items[MT_NCAT]);
	b_oget_men(app_vid, NULL, &g_items[MT_NCAT + 1].ptr, NULL, NULL);
	b_mset_itm(g_menu_id, (W)(MT_NCAT + 1), &g_items[MT_NCAT + 1]);

	sel = b_msel_men(g_menu_id, pos);
	parent = (sel > 0) ? (int)(((unsigned)sel >> 8) & 0xff) : -1;
	child  = (int)((unsigned)sel & 0xff);
	if (parent == MT_NCAT)     { b_wexe_dmn(sel);     return 0; }
	if (parent == MT_NCAT + 1) { b_oexe_apg(0, child); return 0; }
	if (parent < 0 || parent >= MT_NCAT) return 0;
	return pcm_menu_act(parent, child);   /* persistent menu: no b_mdel_men */
}

/* Keyboard command-key -> action via mfnd_key. Returns -1 if no accelerator
 * matched (caller opens the menu), else 0/1 (1 = 終了). */
static W pcm_menu_key(int code) {
	W sel; int parent, child;
	pcm_menu_build();
	if (g_menu_id < 0) return -1;
	sel = b_mfnd_key(g_menu_id, (TC)code);
	if (sel <= 0) return -1;
	parent = (int)(((unsigned)sel >> 8) & 0xff);
	child  = (int)((unsigned)sel & 0xff);
	if (parent < 0 || parent >= MT_NCAT) return -1;
	return pcm_menu_act(parent, child);
}

/* open an audio real-object (by link), read its title + decode, start playing.
 * Shared by the drag-drop path and the EXECREQ launch path. Returns 0 on play. */
static int load_and_play(LINK *lnk) {
	W fd = opn_fil(lnk, F_READ, NULL);
	int r;
	if (fd < 0) { dbg("PCMPlayer: opn_fil rc=%d", (int)fd); return -1; }
	g_mode = 0; dly_tsk(20);                 /* pause feed before touching g_pcm */
	strcpy(g_status, "loading..."); redraw_locked();
	set_title_from_fd(fd);                   /* song title (TC) from real-object name */
	r = load_audio_from_fd(fd);
	cls_fil(fd);
	if (r == 0) {
		g_pcm_pos = 0; g_mode = 2; clk_set(0);   /* repeat mode is player-wide: NOT reset here */
		strcpy(g_status, "Playing"); sound_open();
	} else {
		strcpy(g_status, "load failed (not WAV/MP3?)");
	}
	redraw_locked();
	return r;
}

#ifdef HAVE_MINIZ
/* ---- ZIP playlist (streaming, extract-on-demand) ------------------------- *
 * ZIPs are decompressed directly from the real-object record via a miniz custom-IO
 * callback -- the archive is NEVER loaded whole (they run to 100MB+). At build time
 * only the central directory is read (to list entries); at play time a single entry
 * is stream-inflated, decoded into g_pcm, and freed. */
typedef struct { W fd, rec, base; } ZipIO;     /* miniz IO opaque: a record slice */
/* miniz read callback: read n bytes at (ZIP offset base + file_ofs) from the record.
 * see_rec was done once by zip_reader_open, so only rea_rec (absolute record offset). */
static size_t zip_read_cb(void *opaque, mz_uint64 file_ofs, void *pBuf, size_t n) {
	ZipIO *io = (ZipIO *)opaque;
	W remain = 0, got; UH sub;
	if (rea_rec(io->fd, io->base + (W)file_ofs, (B *)pBuf, (W)n, &remain, &sub) < 0) return 0;
	got = (remain > (W)n) ? (W)n : remain;      /* rea_rec's 5th arg = bytes left from ofs */
	return (size_t)(got > 0 ? got : 0);
}
/* case-insensitive suffix test (ASCII) */
static int ends_with_ci(const char *s, const char *suf) {
	int ls = (int)strlen(s), lf = (int)strlen(suf), i;
	if (ls < lf) return 0;
	for (i = 0; i < lf; i++) {
		char a = s[ls - lf + i], b = suf[i];
		if (a >= 'A' && a <= 'Z') a += 32;
		if (b >= 'A' && b <= 'Z') b += 32;
		if (a != b) return 0;
	}
	return 1;
}
static int is_audio_entry(const char *name) {
	return ends_with_ci(name, ".mp3") || ends_with_ci(name, ".wav")
	    || ends_with_ci(name, ".pcm");
}
/* Locate a ZIP inside an open real-object: the first record whose head carries the
 * local-file-header magic "PK\3\4" (offset 0 or past a small record preamble). Also
 * returns the record's total size. 0 on success. Reads only record heads (cheap for
 * non-ZIP objects). Scans up to 4KB of preamble to match decode_audio's tolerance. */
static int find_zip_rec(W fd, W *out_rec, W *out_off, W *out_total) {
	static UB head[4096];
	W rec;
	for (rec = 0; rec < 64; rec++) {
		W hn, off;
		hn = read_record_head(fd, rec, head, (W)sizeof head);
		if (hn < 22) continue;                     /* min ZIP (end-of-cdir) is 22B */
		for (off = 0; off + 4 <= hn; off++) {
			if (head[off] == 'P' && head[off + 1] == 'K' &&
			    head[off + 2] == 0x03 && head[off + 3] == 0x04) {
				W rn, total = 0; UH sub;
				if (see_rec(fd, rec, 1, &rn) < 0) return -1;
				if (rea_rec(fd, 0, NULL, 0, &total, &sub) < 0) return -1;
				if (total <= off + 22) return -1;
				*out_rec = rec; *out_off = off; *out_total = total;
				return 0;
			}
		}
	}
	return -1;
}
/* Open a ZIP for reading via custom IO from a record slice. Positions the record
 * once (see_rec); zip_read_cb then reads by absolute offset. 0 on success. */
static int zip_reader_open(mz_zip_archive *zip, ZipIO *io, W fd, W rec, W off, W total) {
	W rn;
	memset(zip, 0, sizeof *zip);
	if (see_rec(fd, rec, 1, &rn) < 0) return -1;
	io->fd = fd; io->rec = rec; io->base = off;
	zip->m_pRead = zip_read_cb;
	zip->m_pIO_opaque = io;
	return mz_zip_reader_init(zip, (mz_uint64)(total - off), 0) ? 0 : -1;
}
static void store_basename(char *dst, const char *full) {
	const char *base = full; int j, k;
	for (j = 0; full[j]; j++) if (full[j] == '/' || full[j] == '\\') base = &full[j + 1];
	for (k = 0; base[k] && k < 63; k++) dst[k] = base[k];
	dst[k] = 0;
}
/* Enumerate a ZIP's audio entries (from an already-open fd) as TRK_ZIP tracks.
 * Nothing is extracted here -- only names/indices are recorded. Returns tracks added
 * (0 if it is not really a ZIP: a false-positive magic fails mz_zip_reader_init). */
static int expand_zip(const VLINK *vl, W fd, W rec, W off, W total) {
	mz_zip_archive zip; ZipIO io; mz_uint i, n; int added = 0;
	if (zip_reader_open(&zip, &io, fd, rec, off, total) != 0) return 0;
	n = mz_zip_reader_get_num_files(&zip);
	for (i = 0; i < n && g_pl_n < MAX_TRACKS; i++) {
		mz_zip_archive_file_stat st; Track *t;
		if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
		if (st.m_is_directory) continue;
		if (!is_audio_entry(st.m_filename)) continue;
		if ((W)st.m_uncomp_size < 128) continue;
		t = &g_playlist[g_pl_n];
		t->kind = TRK_ZIP; t->link = *vl;
		t->zrec = rec; t->zoff = off; t->zidx = (W)i;
		store_basename(t->name, st.m_filename);
		g_pl_n++; added++;
	}
	mz_zip_reader_end(&zip);
	return added;
}
/* Stream-inflate a single ZIP entry to a fresh heap buffer (reopen the 実身, read
 * only that entry's bytes). Caller frees. NULL on failure. */
static UB *zip_extract_track(Track *t, W *out_len) {
	mz_zip_archive zip; ZipIO io; W fd, rn, total = 0; UH sub;
	void *p; size_t osz = 0;
	fd = opn_fil((LINK *)&t->link, F_READ, NULL);
	if (fd < 0) return NULL;
	if (see_rec(fd, t->zrec, 1, &rn) < 0 ||
	    rea_rec(fd, 0, NULL, 0, &total, &sub) < 0 || total <= t->zoff) { cls_fil(fd); return NULL; }
	if (zip_reader_open(&zip, &io, fd, t->zrec, t->zoff, total) != 0) { cls_fil(fd); return NULL; }
	p = mz_zip_reader_extract_to_heap(&zip, (mz_uint)t->zidx, &osz, 0);
	mz_zip_reader_end(&zip);
	cls_fil(fd);
	if (!p) return NULL;
	*out_len = (W)osz;
	return (UB *)p;
}
#endif /* HAVE_MINIZ */

/* Add one member (a 仮身) to the playlist: if its real-object is a ZIP, list its audio
 * entries as TRK_ZIP tracks; otherwise (or if the ZIP is empty/invalid) a LINK track. */
static void add_member(const VLINK *vl) {
	W fd = opn_fil((LINK *)vl, F_READ, NULL);
	if (fd >= 0) {
#ifdef HAVE_MINIZ
		W rec = 0, off = 0, total = 0;
		if (find_zip_rec(fd, &rec, &off, &total) == 0 &&
		    expand_zip(vl, fd, rec, off, total) > 0) {   /* real ZIP -> entries added */
			cls_fil(fd);
			return;
		}
#endif
		cls_fil(fd);
	}
	if (g_pl_n < MAX_TRACKS) {
		Track *t = &g_playlist[g_pl_n];
		t->kind = TRK_LINK; t->link = *vl; t->name[0] = 0;
		g_pl_n++;
	}
}

/* Build the playlist from L. If L is a cabinet (has RT_LINK records) each 仮身 is
 * added (a ZIP member expanding into its audio entries); otherwise L itself is the
 * lone audio/ZIP object. */
static int build_playlist(LINK *L) {
	W fd, rt, num = -1, mode = F_FWD;
	int cabcount = 0;
	g_pl_n = 0;
	fd = opn_fil(L, F_READ, NULL);
	if (fd >= 0) {
		VLINK vl;
		while (g_pl_n < MAX_TRACKS &&
		       (rt = fnd_rec(fd, mode, RM_LINK, 0, &num)) >= 0) {
			mode = F_NFWD;                          /* continue from the next record */
			if (rea_rec(fd, 0, (B *)&vl, (W)sizeof(VLINK), NULL, NULL) >= 0) {
				cabcount++;
				add_member(&vl);
			}
		}
		cls_fil(fd);
	}
	if (cabcount > 0) { dbg("PCMPlayer: cabinet members=%d tracks=%d", cabcount, g_pl_n); return g_pl_n; }
	{                                              /* not a cabinet: L is the object */
		VLINK vl;
		memset(&vl, 0, sizeof vl);
		memcpy(&vl, L, sizeof(LINK));              /* LINK is the openable prefix */
		add_member(&vl);
	}
	return g_pl_n;
}

/* set g_title (TC) from an ASCII string (ZIP entry name); ID3 may override later */
static void set_title_from_name(const char *s) {
	int i;
	g_title_n = 0;
	for (i = 0; i < 39 && s[i]; i++) g_title[i] = _asctotc[(unsigned char)s[i]];
	g_title[i] = TNULL; g_title_n = i;
}
#ifdef HAVE_MINIZ
/* play a ZIP entry: stream-inflate it, decode into g_pcm, then free the raw bytes. */
static int play_zip(Track *t) {
	W len = 0; UB *buf; int r;
	g_mode = 0; dly_tsk(20);                        /* pause feed before touching g_pcm */
	strcpy(g_status, "unzipping..."); redraw_locked();
	buf = zip_extract_track(t, &len);
	if (!buf) { strcpy(g_status, "ZIP extract failed"); redraw_locked(); return -1; }
	strcpy(g_status, "loading..."); redraw_locked();
	set_title_from_name(t->name);                  /* ZIP name; decode_audio's ID3 overrides */
	r = decode_audio(buf, len);
	free(buf);                                      /* decoded into g_pcm; drop the raw file */
	if (r == 0) {
		g_pcm_pos = 0; g_mode = 2; clk_set(0);
		strcpy(g_status, "Playing"); sound_open();
	} else {
		strcpy(g_status, "load failed (not WAV/MP3?)");
	}
	redraw_locked();
	return r;
}
#endif
/* play playlist entry idx (TRK_LINK: open the 仮身; TRK_ZIP: stream-inflate + decode). */
static int play_track(int idx) {
	int r;
	if (idx < 0 || idx >= g_pl_n) return -1;
	g_pl_idx = idx;
#ifdef HAVE_MINIZ
	if (g_playlist[idx].kind == TRK_ZIP)
		r = play_zip(&g_playlist[idx]);
	else
#endif
		r = load_and_play((LINK *)&g_playlist[idx].link);
	/* Move the highlight to the new track by POSTING a redraw event, not by drawing
	 * here: play_track runs on the background disp_task during auto-advance, and
	 * drawing the playlist (esp. update_sbar) from a background task both fails and
	 * contends with the main task -> the advance stalls/freezes while the playlist
	 * is open. b_wreq_dsp makes evt_loop redraw it in the proper callback context. */
	if (pl_wid >= 0) b_wreq_dsp(pl_wid);
	return r;
}
/* Load a dropped/opened object: build the playlist (cabinet -> its 仮身; ZIP -> its
 * audio entries; single file -> one track) and play track 0 (auto-advancing). */
static int load_target(LINK *L) {
	int n;
	g_plrow_n = 0;                                 /* new list -> rebuild playlist rows */
	n = build_playlist(L);
	if (n > 0) {
		int r = play_track(0);                     /* repeat mode is player-wide (not reset) */
		redraw_locked();
		return r;
	}
	return -1;
}

/* ---- playlist child window ----------------------------------------------- *
 * A scrollable subwindow listing "N: Title : Artist" (ID3) per track; click a row
 * to jump playback there. Its WINFOREC lives in window[PL_SLOT]; evt_loop
 * delivers its events with that slot's ix. */
static int ap_num_tc(TC *d, int k, long v) {
	char t[12]; int i = 0; unsigned long u;
	if (v < 0) { d[k++] = _asctotc['-']; u = (unsigned long)(-v); } else u = (unsigned long)v;
	if (u == 0) { d[k++] = _asctotc['0']; return k; }
	while (u) { t[i++] = (char)('0' + u % 10); u /= 10; }
	while (i-- > 0) d[k++] = _asctotc[(unsigned char)t[i]];
	return k;
}
/* Build "N: Title : Artist" (TC) for every track by reading each track's ID3 head
 * (falls back to the real-object name). One-time when the window first opens. */
static void plrow_build(void) {
	UB *head = (UB *)malloc(65536);
	int i;
	for (i = 0; i < g_pl_n; i++) {
		TC title[40], artist[40]; int tn = 0, an = 0, k = 0;
		TC *r = g_plrow[i].s;
		k = ap_num_tc(r, 0, i + 1); r[k++] = _asctotc[':']; r[k++] = _asctotc[' '];
		if (g_playlist[i].kind == TRK_ZIP) {                    /* ZIP entry: basename (no extract) */
			const char *nm = g_playlist[i].name; int j;
			for (j = 0; j < 39 && nm[j]; j++) title[tn++] = _asctotc[(unsigned char)nm[j]];
		} else {
			W fd = opn_fil((LINK *)&g_playlist[i].link, F_READ, NULL);
			if (fd >= 0) {
				W rec;
				if (head) for (rec = 0; rec < 16; rec++) {      /* find the ID3 record */
					W got = read_record_head(fd, rec, head, 65536);
					if (got >= 10 && memcmp(head, "ID3", 3) == 0) {
						id3_extract(head, got, title, &tn, artist, &an);
						break;
					}
				}
				if (tn == 0) {                                  /* no ID3 -> object name */
					TC nm[64]; F_STATE st; F_LOCATE lo; int j;
					memset(nm, 0, sizeof nm);
					if (b_ofl_sts(fd, nm, &st, &lo) >= 0)
						for (j = 0; j < 39 && nm[j] != TNULL; j++) title[tn++] = nm[j];
				}
				cls_fil(fd);
			}
		}
		k += tc_join_ta(r + k, 80 - k, title, tn, artist, an);
		r[k] = TNULL; g_plrow[i].n = k;
	}
	if (head) free(head);
	g_plrow_n = g_pl_n;
}
static void pl_clamp(void) {
	W w = pl_vrect.c.right - pl_vrect.c.left, h = pl_vrect.c.bottom - pl_vrect.c.top;
	W mx = pl_frect.c.right - w, my = pl_frect.c.bottom - h;
	if (mx < 0) mx = 0; if (my < 0) my = 0;
	if (pl_vrect.c.left < 0) pl_vrect.c.left = 0;
	if (pl_vrect.c.top  < 0) pl_vrect.c.top  = 0;
	if (pl_vrect.c.left > mx) pl_vrect.c.left = mx;
	if (pl_vrect.c.top  > my) pl_vrect.c.top  = my;
	pl_vrect.c.right = pl_vrect.c.left + w; pl_vrect.c.bottom = pl_vrect.c.top + h;
}
static void pl_update_sbars(void) {
	SCRL_BAR vb, hb; W hi, lo;
	if (window[PL_SLOT].pid[0] < 0 && window[PL_SLOT].pid[1] < 0)
		return;                                /* evt_loop hasn't attached the bars yet */
	hi = (pl_frect.c.bottom > pl_vrect.c.bottom) ? pl_frect.c.bottom : pl_vrect.c.bottom;
	vb.clo = pl_vrect.c.top; vb.chi = pl_vrect.c.bottom; vb.lo = pl_frect.c.top; vb.hi = hi;
	if (vb.clo != g_pl_lastv.clo || vb.chi != g_pl_lastv.chi ||   /* only when changed */
	    vb.lo  != g_pl_lastv.lo  || vb.hi  != g_pl_lastv.hi) {
		g_pl_lastv = vb; update_sbar(PL_SLOT, 0, (W *)&vb);
	}
	lo = (pl_frect.c.right > pl_vrect.c.right) ? pl_frect.c.right : pl_vrect.c.right;
	hb.clo = pl_vrect.c.right; hb.chi = pl_vrect.c.left; hb.lo = lo; hb.hi = pl_frect.c.left;
	if (hb.clo != g_pl_lasth.clo || hb.chi != g_pl_lasth.chi ||
	    hb.lo  != g_pl_lasth.lo  || hb.hi  != g_pl_lasth.hi) {
		g_pl_lasth = hb; update_sbar(PL_SLOT, 1, (W *)&hb);
	}
}
static void redraw_playlist(void) {
	RECT fra; PAT p; int i, x0, top;
	if (pl_wid < 0) return;
	if (g_draw_sem >= 0) wai_sem(g_draw_sem, T_FOREVER);   /* serialise vs main redraw */
	pl_gid = wget_gid(pl_wid);
	if (b_gget_fra(pl_gid, &fra) < 0) { fra.c.left=0; fra.c.top=0; fra.c.right=360; fra.c.bottom=300; }
	b_gset_fra(pl_gid, fra); b_gset_vis(pl_gid, fra);
	/* full content extent + visible size (origin = scroll offset kept in pl_vrect) */
	pl_frect.c.left = 0; pl_frect.c.top = 0;
	pl_frect.c.right = PL_CONTENT_W;
	pl_frect.c.bottom = g_plrow_n * PL_LINEH + 8;
	pl_vrect.c.right  = pl_vrect.c.left + (fra.c.right - fra.c.left);
	pl_vrect.c.bottom = pl_vrect.c.top  + (fra.c.bottom - fra.c.top);
	pl_clamp();
	memset(&p, 0, sizeof p); p.spat.kind = 0; p.spat.hsize = 16; p.spat.vsize = 16;
	p.spat.fgcol = p.spat.bgcol = (COLOR)0x10101018u; p.spat.mask = FILL100;
	b_gfil_rec(pl_gid, fra, &p, (DEG)0, G_STORE);
	x0  = (int)fra.c.left + 8 - (int)pl_vrect.c.left;
	top = (int)fra.c.top;
	for (i = 0; i < g_plrow_n; i++) {
		int sy = top + i * PL_LINEH - (int)pl_vrect.c.top;
		if (sy + PL_LINEH < (int)fra.c.top || sy > (int)fra.c.bottom) continue;   /* clip */
		if (i == g_pl_idx) {                        /* highlight the playing track */
			RECT hr; PAT hp;
			hr.c.left = fra.c.left; hr.c.right = fra.c.right; hr.c.top = sy; hr.c.bottom = sy + PL_LINEH;
			memset(&hp, 0, sizeof hp); hp.spat.kind = 0; hp.spat.hsize = 16; hp.spat.vsize = 16;
			hp.spat.fgcol = hp.spat.bgcol = (COLOR)0x10305088u; hp.spat.mask = FILL100;
			b_gfil_rec(pl_gid, hr, &hp, (DEG)0, G_STORE);
		}
		/* baseline lowered (sy+18, was sy+16) so the text sits vertically CENTERED in the
		 * PL_LINEH(22)-tall highlight box -- it was hugging the box's top edge, which made
		 * the blue box look shifted down and not surrounding the title. */
		draw_tc(pl_gid, x0, sy + PL_LINEH - 4, (COLOR)0x10FFFFFFu, g_plrow[i].s, g_plrow[i].n);
	}
	pl_update_sbars();
}
static void playlist_open(void) {
	RECT vr; TC t[16]; int i;
	static const char *nm = "Playlist";
	if (pl_wid >= 0) { redraw_playlist(); return; }
	if (!g_plrow_n && g_pl_n > 0) plrow_build();
	for (i = 0; nm[i] && i < 15; i++) t[i] = _asctotc[(unsigned char)nm[i]];
	t[i] = TNULL;
	vr.c.left = (int)app_r.c.left + 30; vr.c.top = (int)app_r.c.top + 30;
	vr.c.right = vr.c.left + 360; vr.c.bottom = vr.c.top + 320;
	pl_wid = wopn_wnd(WA_NORMAL, app_pwid, &vr, NULL, 2, t, &bgpat, NULL);  /* WA_NORMAL = +scroll bars */
	if (pl_wid < 0) { pl_wid = -1; return; }
	b_osta_prc(app_vid, pl_wid);
	pl_gid = wget_gid(pl_wid);
	window[PL_SLOT].wid = pl_wid; window[PL_SLOT].chgmod = 0x10 + W_MOVE;   /* register slot */
	/* Attach the native scroll bars EXPLICITLY and synchronously -- wget_bar fills
	 * pid[] with the real right/bottom/left
	 * bar part IDs. Relying on evt_loop to attach them lazily did NOT work for a window
	 * opened mid-loop: the bars were never bound, so update_sbar had nothing to drive and
	 * the knob stayed at the WM default until a manual resize/click. */
	window[PL_SLOT].pid[0] = window[PL_SLOT].pid[1] = window[PL_SLOT].pid[2] = -1;
	(void)b_wget_bar(pl_wid, &window[PL_SLOT].pid[0],   /* rbar (vertical)   */
	                         &window[PL_SLOT].pid[1],   /* bbar (horizontal) */
	                         &window[PL_SLOT].pid[2]);  /* lbar (left)       */
	pl_vrect.c.left = 0; pl_vrect.c.top = 0; pl_vrect.c.right = 360; pl_vrect.c.bottom = 320;
	pl_frect = pl_vrect;
	g_pl_lastv.clo = g_pl_lastv.chi = g_pl_lastv.lo = g_pl_lastv.hi = -1;   /* force re-push */
	g_pl_lasth.clo = g_pl_lasth.chi = g_pl_lasth.lo = g_pl_lasth.hi = -1;
	redraw_playlist();   /* bars already attached via wget_bar -> knob is sized right here */
}
static void playlist_close(void) {
	if (pl_wid < 0) return;
	wcls_wnd(pl_wid, 0);
	pl_wid = -1; pl_gid = -1;
	window[PL_SLOT].wid = -1;                       /* mark slot closed (evt_loop skips it) */
}
static void pl_scroll(W sts, W diff) {
	PNT d = chk_scroll(sts, diff, PL_LINEH, pl_vrect, pl_frect);
	if (d.x == 0 && d.y == 0) return;
	pl_vrect.c.left -= d.x; pl_vrect.c.right -= d.x;
	pl_vrect.c.top  -= d.y; pl_vrect.c.bottom -= d.y;
	pl_clamp();
	redraw_playlist();
}
static void pl_click(void) {
	PNT raw = wevt.e.pos, rel = raw;    RECT fra;    int y, row;
	if (pl_gid < 0) return;
	if (b_gget_fra(pl_gid, &fra) < 0) return;
	(void)b_gcnv_rel(pl_gid, &rel);     /* absolute -> GID (may already be GID; see cb_pres) */
	/* use whichever mapping lands inside the work area (coord convention varies here) */
	if (raw.y >= fra.c.top && raw.y <= fra.c.bottom &&
	    raw.x >= fra.c.left && raw.x <= fra.c.right) y = (int)raw.y;
	else y = (int)rel.y;
	row = (y - (int)fra.c.top + (int)pl_vrect.c.top) / PL_LINEH;
	if (row >= 0 && row < g_pl_n) {
		g_pl_idx = row;                            /* move the blue highlight to the clicked */
		redraw_playlist();                         /* row NOW -- before the (slow) decode, so  */
		load_lock();                               /* the click gives instant visual feedback  */
		(void)play_track(row);
		load_unlock();
	}
}


/* read the dropped 仮身 from the tray and load its audio + title */
static void process_paste(void) {
	W sz = 0, n, i;
	TRAYREC *data;
	g_paste_pending = 0;
	if (tget_dat(NULL, 0, &sz, -1) < 0 || sz <= 0) { dbg("PCMPlayer: paste tray empty sz=%d", (int)sz); return; }
	data = (TRAYREC *)malloc((size_t)sz);
	if (!data) return;
	n = tget_dat(data, sz, NULL, -1);
	dbg("PCMPlayer: process_paste records=%d", (int)n);
	for (i = 0; i < n; i++) {
		dbg("PCMPlayer: tray[%d] id=%d len=%d", (int)i, (int)data[i].id, (int)data[i].len);
		/* Only the leading VLINK is dereferenced (vr->vlnk), so require just
		 * sizeof(VLINK), NOT sizeof(TR_VOBJREC). The real tray 仮身 record is ~82B
		 * (VLINK + a short VOBJSEG); requiring the full TR_VOBJREC wrongly rejected it
		 * and silently dropped every real audio file. */
		if (data[i].id == TR_VOBJ && data[i].dt != NULL &&
		    data[i].len >= (W)sizeof(VLINK)) {
			TR_VOBJREC *vr = (TR_VOBJREC *)data[i].dt;
			load_lock();
			(void)load_target((LINK *)&vr->vlnk);   /* cabinet -> playlist, else single */
			load_unlock();
			break;
		}
	}
	free(data);
	tset_dat(NULL, 0);
}

/* ---- evt_loop callbacks -------------------------------------------------- */
/* NOTE: the periodic redraw AND track auto-advance are done by pcm_task, NOT here
 * -- BTRON only calls idlefn while GUI events flow, so anything time-driven here
 * would stall without mouse motion. cb_idle only services the (event-driven) drop. */
static VOID cb_idle(void) {
	if (g_paste_pending) { process_paste(); return; }
	slp_tsk(50);
}
static VOID cb_disp(W ix, W mode, RECT *r) {
	(void)mode; (void)r;
	if (ix == PL_SLOT) redraw_playlist(); else redraw_locked();
}
/* keyboard: Ctrl+letter shortcuts, else 命令/右ボタンでメニュー. On BTRON, Ctrl+<letter>
 * arrives EITHER as a control char (0x01..0x1A) in code, OR as the letter with the
 * 命令 modifier (ES_CMD). Accept both, run the action, and swallow the key (do NOT
 * also open the menu). Non-shortcut keys fall through to the existing menu trigger. */
static W cb_key(void) {
	UW stat = wevt.e.stat;
	int code = (int)wevt.e.data.key.code;
	/* command key (ES_CMD keyboard) -> menu accelerator via mfnd_key over the
	 * persistent menu's MC_KEY1 items: Ctrl+E/P/S/B/N -> 終了/再生/
	 * 停止/前へ/次へ. No match -> open the menu. Right mouse (ES_BUT2) always opens
	 * it. Replaces the old control-char / ES_CMD+letter conversion. */
	if ((stat & ES_CMD) && !(stat & ES_BUT2)) {
		W r = pcm_menu_key(code);
		if (r >= 0) return r;                 /* accelerator matched (1 = 終了) */
		return do_menu();
	}
	if (stat & (ES_CMD | ES_BUT2)) return do_menu();
	return 0;
}
static W    cb_menu(void) { return do_menu(); }
/* Closing the playlist subwindow just closes it; only the main window's close ends
 * the app (return 1). */
static W    cb_fin(W ix)  { if (ix == PL_SLOT) { playlist_close(); return 0; } return 1; }
/* scroll bar dragged (playlist window only; the main window has none). */
static VOID cb_scrl(W ix, W sts, W diff) { if (ix == PL_SLOT) pl_scroll(sts, diff); }
/* PD press: if it lands on the self-drawn seek slider, jump the playback position
 * to the clicked x-fraction (seek to that second). The event position's coordinate
 * system (absolute vs GID/window) is not 100% certain across BTRON versions, so we
 * hit-test BOTH the raw wevt.e.pos AND its b_gcnv_rel (absolute->GID) mapping against
 * g_slider_r and use whichever lands in the track. A start-of-call log confirms the
 * handler fires and shows the coordinates. */
static W cb_pres(W ix) {
	PNT raw = wevt.e.pos;      /* as delivered by evt_loop         */
	PNT rel = raw;             /* absolute -> GID coords (attempt) */
	int use_rel, use_raw, trackw;
	PNT hit;
	W np;
	if (ix == PL_SLOT) { pl_click(); return 0; }   /* click a playlist row -> jump there */
	(void)b_gcnv_rel(win_gid, &rel);
	dbg("PCMPlayer: press raw=(%d,%d) rel=(%d,%d) sldrOK=%d L=%d R=%d T=%d B=%d",
	    (int)raw.x, (int)raw.y, (int)rel.x, (int)rel.y, g_slider_ok,
	    (int)g_slider_r.c.left, (int)g_slider_r.c.right,
	    (int)g_slider_r.c.top,  (int)g_slider_r.c.bottom);
	if (!g_slider_ok || !g_pcm || g_pcm_frames <= 0) return 0;
	use_rel = (rel.x >= g_slider_r.c.left && rel.x <= g_slider_r.c.right &&
	           rel.y >= g_slider_r.c.top  && rel.y <= g_slider_r.c.bottom);
	use_raw = (raw.x >= g_slider_r.c.left && raw.x <= g_slider_r.c.right &&
	           raw.y >= g_slider_r.c.top  && raw.y <= g_slider_r.c.bottom);
	if (!use_rel && !use_raw) return 0;    /* not on the slider */
	hit = use_rel ? rel : raw;
	trackw = (int)(g_slider_r.c.right - g_slider_r.c.left);
	if (trackw <= 0) return 0;
	np = (W)(((long long)((int)hit.x - (int)g_slider_r.c.left) * g_pcm_frames) / trackw);
	if (np < 0) np = 0;
	if (np >= g_pcm_frames) np = g_pcm_frames - 1;
	g_pcm_pos = np;
	clk_set(np);                       /* re-anchor the display clock to the seek point */
	redraw_locked();
	return 0;
}
static W    cb_paste(W ix, PNT pos) {
	(void)pos;
	dbg("PCMPlayer: cb_paste ix=%d", (int)ix);
	if (ix != 0) return W_NAK;
	g_paste_pending = 1;
	wevt.e.pos.x = 0x8000; wevt.e.pos.y = 0x8000;   /* copy sentinel: keep source 仮身 */
	return W_ACK;
}
static VOID cb_vobj(W ix) { (void)ix; }

static WFUNCREC wfunc = {
	NULL, cb_idle, NULL, cb_menu, cb_disp, NULL, cb_key,
	cb_pres, cb_fin, cb_paste, NULL, cb_scrl, NULL, cb_vobj   /* scrlfn = cb_scrl */
};
/* [0]=main, [1]=playlist child (wid=-1 => closed/skipped until opened),
 * [2]=wid==0 terminator. pid[]={-1,-1,-1} so evt_loop attaches native scroll bars. */
static WINFOREC window[3] = {
	{  0, 0x10 + W_MOVE, {{0, 0, 0, 0}}, {-1, -1, -1}, {0, 0} },
	{ -1, 0x10 + W_MOVE, {{0, 0, 0, 0}}, {-1, -1, -1}, {0, 0} },
	{  0, 0,             {{0, 0, 0, 0}}, { 0,  0,  0}, {0, 0} }
};

static int open_window(void) {
	RECT vr; TC title[16]; int i;
	int x = (int)app_r.c.left, y = (int)app_r.c.top;
	static const char *t = "PCM Player";
	for (i = 0; t[i] && i < 15; i++) title[i] = _asctotc[(unsigned char)t[i]];
	title[i] = TNULL;
	if (x < 0 || x > 4000) x = 80;
	if (y < 0 || y > 4000) y = 60;
	vr.c.left = x; vr.c.top = y; vr.c.right = x + WIN_W; vr.c.bottom = y + WIN_H;
	win_wid = wopn_wnd(WA_SIZE | WA_HHDL | WA_VHDL, app_pwid, &vr, NULL, 2, title, &bgpat, NULL);
	if (win_wid < 0) { dbg("PCMPlayer: wopn_wnd=%d", (int)win_wid); return (int)win_wid; }
	b_osta_prc(app_vid, win_wid);
	win_gid = wget_gid(win_wid);
	window[0].wid = win_wid; window[0].chgmod = 0x10 + W_MOVE;
	window[0].pid[0] = window[0].pid[1] = window[0].pid[2] = -1;
	window[1].wid = -1;                          /* playlist slot: closed until opened */
	window[1].pid[0] = window[1].pid[1] = window[1].pid[2] = -1;
	window[2].wid = 0;                           /* terminator */
	return 0;
}

EXPORT W MAIN(MESSAGE *msg) {
	dbg("PCMPlayer: MAIN type=%d", (int)msg->msg_type);
	chg_wrk(NULL); opendbox(NULL, 0, 0); getscreen(); initstdpnl();
	set_vol_level(5);                       /* default 50% */
	if (msg->msg_type == EXECREQ) {
		M_EXECREQ *cmd = (M_EXECREQ *)msg;
		app_pwid = cmd->pwid; app_vid = cmd->vid; app_r = cmd->r;
		app_lnk = cmd->lnk;                 /* the opened audio object (to auto-load) */
		app_self = cmd->self; app_has_lnk = 1;
		dbg("PCMPlayer: EXECREQ pwid=%d vid=%d", (int)app_pwid, (int)app_vid);
	}
	{ W d1 = dopn_dat(NULL); W d2 = app_has_lnk ? dopn_dat(&app_self) : 0; (void)d1; (void)d2; }
	if (open_window() < 0) return 1;
	g_draw_sem = (ID)cre_sem(1, SEM_EXCL);   /* serialise pcm_task redraw vs evt_loop cbs */
	g_load_sem = (ID)cre_sem(1, SEM_EXCL);   /* serialise auto-advance vs drop/Prev/Next    */
	if (sound_open() < 0) { dbg("PCMPlayer: device open FAILED"); strcpy(g_status, "no sound device"); }
	redraw_locked();
	start_task();
	/* 原紙(=キャビネット)型: opened by executing the cabinet -> EXECREQ.lnk is that
	 * cabinet. load_target reads its 仮身/LINK records into a playlist and plays them
	 * (auto-advancing). If lnk is a plain audio object it plays that single file; if
	 * it is neither (e.g. an accessory-style launch) it fails quietly to the drop hint.
	 * You can also DROP a cabinet (or a WAV/MP3) 仮身 onto the window at any time. */
	if (app_has_lnk) {
		int r;
		load_lock();
		r = load_target(&app_lnk);
		load_unlock();
		if (r != 0 && g_pl_n <= 1) { g_status[0] = 0; redraw_locked(); }
	}
	evt_loop(&wfunc, window);
	stop_task();
	playlist_close();                            /* close the playlist child if still open */
	if (g_draw_sem >= 0) { del_sem(g_draw_sem); g_draw_sem = -1; }
	if (g_load_sem >= 0) { del_sem(g_load_sem); g_load_sem = -1; }
	sound_close();
	if (g_pcm) free(g_pcm);
	if (app_has_lnk && app_vid > 0) (void)oend_prc(app_vid, NULL, 0);
	wcls_wnd(win_wid, 0);
	closedbox();
	return 0;
}
