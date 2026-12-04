/* RSX renderer: the GPU draws stars, atmosphere, the textured globe, station dots, the cached UI layer and sprites.
 * The PPU only builds small vertex lists and re-uploads UI textures when they change. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <malloc.h>
#include <ppu-types.h>
#include <rsx/rsx.h>
#include "rsxutil.h"
#include "gpu.h"
#include "log.h"

#include "vs2d_vpo.h"
#include "fs2d_fpo.h"
#include "vsglobe_vpo.h"
#include "fsglobe_fpo.h"

struct Prog { rsxVertexProgram *vp; void *vucode; rsxFragmentProgram *fp; void *fucode; u32 foff; };
static Prog P2D, PGLOBE;
static rsxProgramConst *c2d_scr, *cg_east, *cg_north, *cg_view, *cg_scr;
static int u2d_tex, ug_tex;

struct Tex { u32 *mem[FRAME_BUFFER_COUNT]; u32 off[FRAME_BUFFER_COUNT]; int w, h, cur, fmt; bool dbl; };
static Tex T[TEX_COUNT];
static u16 *earth_hi, *earth_lo; static u32 earth_hi_off, earth_lo_off;
static int W, H;

/* globe mesh */
struct GV { float x, y, z, u, v; };
static GV *gverts; static u16 *gidx; static u32 gverts_off, gidx_off; static int gnidx;
/* sprites (double buffered, drawn with indexed triangles) */
struct SV { float x, y, u, v, r, g, b, a; };
#define MAX_SPRITES 8192
#define MAX_QUAD_BATCH 1024
static SV *sverts[FRAME_BUFFER_COUNT]; static u32 sverts_off[FRAME_BUFFER_COUNT]; static int sframe = 0, scursor = 0;
static u16 *qidx; static u32 qidx_off;
static int cur_prog = 0;

static void load_prog(Prog &p, const void *vpo, const void *fpo)
{
	u32 sz;
	p.vp = (rsxVertexProgram *)vpo;
	rsxVertexProgramGetUCode(p.vp, &p.vucode, &sz);
	p.fp = NULL;
	if (fpo) {
		p.fp = (rsxFragmentProgram *)fpo;
		void *uc = NULL; sz = 0; rsxFragmentProgramGetUCode(p.fp, &uc, &sz);
		p.fucode = (uc && sz) ? rsxMemalign(64, sz) : NULL;
		if (p.fucode) { memcpy(p.fucode, uc, sz); __sync_synchronize(); rsxAddressToOffset(p.fucode, &p.foff); }
	}
}

static void tex_alloc(int slot, int w, int h, bool dbl)
{
	Tex &t = T[slot]; t.w = w; t.h = h; t.dbl = dbl; t.cur = 0;
	int nbuf = dbl ? FRAME_BUFFER_COUNT : 1;
	for (int i = 0; i < nbuf; i++) {
		t.mem[i] = (u32 *)rsxMemalign(128, (size_t)w * h * 4);
		if (!t.mem[i]) {
			for (int k = 0; k < i; k++) { rsxFree(t.mem[k]); t.mem[k] = NULL; }
			for (int k = i; k < FRAME_BUFFER_COUNT; k++) t.mem[k] = NULL;
			return;
		}
		memset(t.mem[i], 0, (size_t)w * h * 4);
		rsxAddressToOffset(t.mem[i], &t.off[i]);
	}
	__sync_synchronize();
	if (!dbl) {
		for (int i = 1; i < FRAME_BUFFER_COUNT; i++) { t.mem[i] = t.mem[0]; t.off[i] = t.off[0]; }
	}
}

void gpu_upload(int slot, const u32 *argb, int w, int h)
{
	if (slot < 0 || slot >= TEX_COUNT || !argb || w <= 0 || h <= 0) return;
	Tex &t = T[slot];
	if (!t.mem[0] || w != t.w || h != t.h) {
		if (t.mem[0]) {
			int nbuf = t.dbl ? FRAME_BUFFER_COUNT : 1;
			for (int i = 0; i < nbuf; i++) if (t.mem[i]) rsxFree(t.mem[i]);
			for (int i = 0; i < FRAME_BUFFER_COUNT; i++) t.mem[i] = NULL;
		}
		tex_alloc(slot, w, h, slot == TEX_UI || slot == TEX_HUD || slot == TEX_TOAST || slot == TEX_HINT);
	}
	int dst = t.dbl ? (t.cur + 1) % FRAME_BUFFER_COUNT : 0;
	if (!t.mem[dst]) return;
	memcpy(t.mem[dst], argb, (size_t)w * h * 4);
	__sync_synchronize();
	t.cur = dst;
}

static void bind_tex(int unit, u32 offset, int w, int h, bool rgb565, bool linear_filter, bool repeat_u)
{
	gcmTexture tx;
	memset(&tx, 0, sizeof tx);
	tx.format = (rgb565 ? GCM_TEXTURE_FORMAT_R5G6B5 : GCM_TEXTURE_FORMAT_A8R8G8B8) | GCM_TEXTURE_FORMAT_LIN;
	tx.mipmap = 1;
	tx.dimension = GCM_TEXTURE_DIMS_2D;
	tx.cubemap = GCM_FALSE;
	tx.remap = ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
	            (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
	            (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
	            (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
	            (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
	            (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
	            (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
	            (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
	tx.width = w; tx.height = h; tx.depth = 1;
	tx.location = GCM_LOCATION_RSX;
	tx.pitch = w * (rgb565 ? 2 : 4);
	tx.offset = offset;
	rsxLoadTexture(context, unit, &tx);
	rsxTextureControl(context, unit, GCM_TRUE, 0 << 8, 0 << 8, GCM_TEXTURE_MAX_ANISO_1);
	u32 f = linear_filter ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST;
	rsxTextureFilter(context, unit, 0, f, f, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
	rsxTextureWrapMode(context, unit, repeat_u ? GCM_TEXTURE_REPEAT : GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
}

static void vparam(const rsxVertexProgram *vp, const rsxProgramConst *c, const float *v) { if (c) rsxSetVertexProgramParameter(context, vp, c, v); }
static int tex_index(rsxFragmentProgram *fp, const char *name) { rsxProgramAttrib *a = rsxFragmentProgramGetAttrib(fp, name); return a ? a->index : 0; }
static void attr(int a, u32 off, int stride, int n) { rsxBindVertexArrayAttrib(context, a, 0, off, stride, n, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX); }
static void attr_off(int a) { rsxBindVertexArrayAttrib(context, a, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX); }
static void attrs_clear() { for (int a = 0; a < 16; a++) attr_off(a); }

static void build_globe_mesh()
{
	const int LAT = 36, LON = 72;
	int nv = (LAT + 1) * (LON + 1);
	gverts = (GV *)rsxMemalign(128, nv * sizeof(GV));
	gnidx = LAT * LON * 6;
	gidx = (u16 *)rsxMemalign(128, gnidx * 2);
	if (!gverts || !gidx) return;
	const float d = 3.14159265f / 180.f;
	for (int i = 0; i <= LAT; i++) {
		float lat = 90.f - 180.f * i / LAT;
		for (int j = 0; j <= LON; j++) {
			float lon = -180.f + 360.f * j / LON;
			GV &v = gverts[i * (LON + 1) + j];
			v.x = cosf(lat * d) * cosf(lon * d); v.y = cosf(lat * d) * sinf(lon * d); v.z = sinf(lat * d);
			v.u = (float)j / LON; v.v = (float)i / LAT;
		}
	}
	int k = 0;
	for (int i = 0; i < LAT; i++) for (int j = 0; j < LON; j++) {
		u16 a = i * (LON + 1) + j, b = a + 1, c = a + (LON + 1), e = c + 1;
		gidx[k++] = a; gidx[k++] = c; gidx[k++] = b; gidx[k++] = b; gidx[k++] = c; gidx[k++] = e;
	}
	__sync_synchronize();
	rsxAddressToOffset(gverts, &gverts_off); rsxAddressToOffset(gidx, &gidx_off);
}

static void set_env()
{
	rsxSetColorMask(context, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
	rsxSetColorMaskMrt(context, 0);
	f32 scale[4] = { W * 0.5f, H * -0.5f, 0.5f, 0.f }, offset[4] = { W * 0.5f, H * 0.5f, 0.5f, 0.f };
	rsxSetViewport(context, 0, 0, W, H, 0.f, 1.f, scale, offset);
	rsxSetScissor(context, 0, 0, W, H);
	for (int i = 0; i < 8; i++) rsxSetViewportClip(context, i, W, H);
	rsxSetZMinMaxControl(context, GCM_FALSE, GCM_TRUE, GCM_FALSE);
	rsxSetShadeModel(context, GCM_SHADE_MODEL_SMOOTH);
	rsxSetFrontFace(context, GCM_FRONTFACE_CCW);
	rsxSetCullFaceEnable(context, GCM_FALSE);
	rsxSetUserClipPlaneControl(context, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
	                           GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
}

bool gpu_init(int w, int h)
{
	W = w; H = h;
	load_prog(P2D, vs2d_vpo, fs2d_fpo);
	load_prog(PGLOBE, vsglobe_vpo, fsglobe_fpo);
	c2d_scr = rsxVertexProgramGetConst(P2D.vp, "scr");
	u2d_tex = tex_index(P2D.fp, "tex");
	cg_east = rsxVertexProgramGetConst(PGLOBE.vp, "east"); cg_north = rsxVertexProgramGetConst(PGLOBE.vp, "north");
	cg_view = rsxVertexProgramGetConst(PGLOBE.vp, "view"); cg_scr = rsxVertexProgramGetConst(PGLOBE.vp, "scr");
	ug_tex = tex_index(PGLOBE.fp, "tex");
	rg_log("gpu_init: 2d scr=%p | globe e=%p n=%p v=%p s=%p | tex2d=%d texg=%d | cb=%u",
	       c2d_scr, cg_east, cg_north, cg_view, cg_scr, u2d_tex, ug_tex,
	       context ? (u32)((char *)context->end - (char *)context->begin) : 0);
	for (int i = 0; i < FRAME_BUFFER_COUNT; i++) {
		sverts[i] = (SV *)rsxMemalign(128, MAX_SPRITES * 4 * sizeof(SV));
		if (sverts[i]) rsxAddressToOffset(sverts[i], &sverts_off[i]);
	}
	qidx = (u16 *)rsxMemalign(128, MAX_QUAD_BATCH * 6 * sizeof(u16));
	if (qidx) {
		for (int i = 0; i < MAX_QUAD_BATCH; i++) {
			u16 b = (u16)(i * 4);
			qidx[i * 6 + 0] = b + 0; qidx[i * 6 + 1] = b + 1; qidx[i * 6 + 2] = b + 2;
			qidx[i * 6 + 3] = b + 0; qidx[i * 6 + 4] = b + 2; qidx[i * 6 + 5] = b + 3;
		}
		__sync_synchronize();
		rsxAddressToOffset(qidx, &qidx_off);
	}
	set_env();
	attrs_clear();
	build_globe_mesh();
	earth_lo = (u16 *)rsxMemalign(128, 64 * 64 * 2);
	if (earth_lo) {
		for (int i = 0; i < 64 * 64; i++) earth_lo[i] = 0x0947;
		__sync_synchronize();
		rsxAddressToOffset(earth_lo, &earth_lo_off);
	}
	return true;
}

bool gpu_load_earth(const char *path)
{
	FILE *f = fopen(path, "rb"); if (!f) return false;
	const int w = 4096, h = 2048;
	u16 *buf = (u16 *)malloc((size_t)w * h * 2);
	bool ok = buf && fread(buf, 2, (size_t)w * h, f) == (size_t)w * h;   /* file is big-endian = native */
	fclose(f);
	rg_log("gpu_load_earth: read %s", ok ? "ok" : "FAILED");
	if (!ok) { free(buf); return false; }
	u16 *hi = (u16 *)rsxMemalign(128, (size_t)w * h * 2);
	if (!hi) { free(buf); rg_log("gpu_load_earth: rsxMemalign hi FAILED"); return false; }
	memcpy(hi, buf, (size_t)w * h * 2);
	earth_hi = hi;
	/* 1024x512 version for zoomed-out views (avoids shimmering without mipmaps) */
	const int lw = 1024, lh = 512;
	u16 *lo = (u16 *)malloc(lw * lh * 2);
	u16 *lo_rsx = lo ? (u16 *)rsxMemalign(128, lw * lh * 2) : NULL;
	if (lo && lo_rsx) {
		for (int y = 0; y < lh; y++) for (int x = 0; x < lw; x++) {
			u32 r = 0, g = 0, b = 0;
			for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) { u16 p = buf[(y * 4 + j) * w + x * 4 + i]; r += p >> 11; g += (p >> 5) & 63; b += p & 31; }
			lo[y * lw + x] = (u16)(((r / 16) << 11) | ((g / 16) << 5) | (b / 16));
		}
		memcpy(lo_rsx, lo, lw * lh * 2);
		if (earth_lo) rsxFree(earth_lo);
		earth_lo = lo_rsx;
		rsxAddressToOffset(earth_lo, &earth_lo_off);
	} else {
		if (lo_rsx) rsxFree(lo_rsx);
		/* keep 64x64 fallback in earth_lo; force hi-res branch by clearing earth_lo? keep fallback */
	}
	__sync_synchronize();
	free(lo); free(buf);
	rsxAddressToOffset(earth_hi, &earth_hi_off);
	return true;
}

static void blend_premul(bool on)
{
	rsxSetBlendEnable(context, on ? GCM_TRUE : GCM_FALSE);
	if (on) { rsxSetBlendFunc(context, GCM_ONE, GCM_ONE_MINUS_SRC_ALPHA, GCM_ONE, GCM_ONE_MINUS_SRC_ALPHA); rsxSetBlendEquation(context, GCM_FUNC_ADD, GCM_FUNC_ADD); }
}

/* sprites batched per texture, in order */
static void draw_sprites(const Sprite *s, int ns)
{
	if (ns <= 0 || !s || !sverts[sframe] || !qidx || !P2D.fucode) return;
	if (scursor + ns > MAX_SPRITES) ns = MAX_SPRITES - scursor;
	if (ns <= 0) return;
	SV *v = sverts[sframe] + scursor * 4; u32 voff = sverts_off[sframe] + scursor * 4 * sizeof(SV);
	scursor += ns;
	for (int i = 0; i < ns; i++) {
		const Sprite &q = s[i];
		float cx = q.x + q.w / 2, cy = q.y + q.h / 2, hw = q.w / 2, hh = q.h / 2;
		float cs = 1.f, sn = 0.f;
		if (q.rot != 0.f) { cs = cosf(q.rot); sn = sinf(q.rot); }
		const float ox[4] = { -hw, hw, hw, -hw }, oy[4] = { -hh, -hh, hh, hh };
		const float us[4] = { q.u0, q.u1, q.u1, q.u0 }, vs[4] = { q.v0, q.v0, q.v1, q.v1 };
		for (int c = 0; c < 4; c++) {
			SV &o = v[i * 4 + c];
			o.x = cx + ox[c] * cs - oy[c] * sn; o.y = cy + ox[c] * sn + oy[c] * cs;
			o.u = us[c]; o.v = vs[c]; o.r = q.r; o.g = q.g; o.b = q.b; o.a = q.a;
		}
	}
	__sync_synchronize();
	rsxInvalidateVertexCache(context);
	if (cur_prog != 1) {
		rsxLoadVertexProgram(context, P2D.vp, P2D.vucode);
		float scr[4] = { 2.f / W, 2.f / H, 0, 0 };
		vparam(P2D.vp, c2d_scr, scr);
		rsxLoadFragmentProgramLocation(context, P2D.fp, P2D.foff, GCM_LOCATION_RSX);
		cur_prog = 1;
	}
	int start = 0;
	while (start < ns) {
		int tex = s[start].tex, end = start + 1;
		while (end < ns && s[end].tex == tex) end++;
	if (tex >= 0 && tex < TEX_COUNT) {
			Tex &t = T[tex];
			if (t.mem[0]) {
				rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
				bind_tex(u2d_tex, t.off[t.cur], t.w, t.h, false, tex == TEX_ATLAS, false);
				for (int f = start; f < end; f += MAX_QUAD_BATCH) {
					int cnt = end - f < MAX_QUAD_BATCH ? end - f : MAX_QUAD_BATCH;
					u32 boff = voff + (u32)f * 4 * sizeof(SV);
					attr(GCM_VERTEX_ATTRIB_POS, boff, sizeof(SV), 2);
					attr(GCM_VERTEX_ATTRIB_TEX0, boff + 8, sizeof(SV), 2);
					attr(GCM_VERTEX_ATTRIB_COLOR0, boff + 16, sizeof(SV), 4);
					rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, qidx_off, cnt * 6, GCM_INDEX_TYPE_16B, GCM_LOCATION_RSX);
				}
			}
		}
		start = end;
	}
}

void gpu_frame(const GlobeView &g, const Sprite *bg, int nbg, const Sprite *dots, int ndots, const Sprite *s, int ns)
{
	static u32 gframe_id = 0; gframe_id++;
	sframe = (sframe + 1) % FRAME_BUFFER_COUNT; scursor = 0; cur_prog = 0;
	rsxSetWriteCommandLabel(context, 70, (gframe_id << 8) | 0x01u);
	set_env();
	rsxSetClearColor(context, 0x03060D);
	rsxSetClearDepthStencil(context, 0xffff);
	rsxClearSurface(context, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A | GCM_CLEAR_Z);
	rsxSetDepthTestEnable(context, GCM_FALSE);
	rsxSetDepthWriteEnable(context, GCM_FALSE);
	blend_premul(true);
	rsxInvalidateVertexCache(context);

	/* 1. background: stars + atmosphere glow */
	draw_sprites(bg, nbg);
	rsxSetWriteCommandLabel(context, 70, (gframe_id << 8) | 0x02u);

	RG_STAGE(20);
	/* 2. globe */
	const float d = 3.14159265f / 180.f;
	float sl = sinf(g.lon * d), cl = cosf(g.lon * d), sp = sinf(g.lat * d), cp = cosf(g.lat * d);
	float east[4] = { -sl, cl, 0, g.R }, north[4] = { -sp * cl, -sp * sl, cp, 0 }, view[4] = { cp * cl, cp * sl, sp, 0 };
	float scr[4] = { g.cx, g.cy, 2.f / W, 2.f / H };
	if (g.show_globe && gverts && gidx && PGLOBE.fucode) {
		blend_premul(false);
		rsxSetDepthTestEnable(context, GCM_TRUE); rsxSetDepthFunc(context, GCM_LESS); rsxSetDepthWriteEnable(context, GCM_TRUE);
		rsxLoadVertexProgram(context, PGLOBE.vp, PGLOBE.vucode);
		vparam(PGLOBE.vp, cg_east, east);
		vparam(PGLOBE.vp, cg_north, north);
		vparam(PGLOBE.vp, cg_view, view);
		vparam(PGLOBE.vp, cg_scr, scr);
		rsxLoadFragmentProgramLocation(context, PGLOBE.fp, PGLOBE.foff, GCM_LOCATION_RSX);
		cur_prog = 2;
		rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
		bool hi = (g.R * 2.f > 1100.f || !earth_lo);
		if (earth_hi) bind_tex(ug_tex, hi ? earth_hi_off : earth_lo_off, hi ? 4096 : 1024, hi ? 2048 : 512, true, true, true);
		else if (earth_lo) bind_tex(ug_tex, earth_lo_off, 64, 64, true, true, true);    /* plain ocean fallback */
		attr_off(GCM_VERTEX_ATTRIB_COLOR0);
		attr(GCM_VERTEX_ATTRIB_POS, gverts_off, sizeof(GV), 3);
		attr(GCM_VERTEX_ATTRIB_TEX0, gverts_off + 12, sizeof(GV), 2);
		rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, gidx_off, gnidx, GCM_INDEX_TYPE_16B, GCM_LOCATION_RSX);
		rsxSetDepthTestEnable(context, GCM_FALSE); rsxSetDepthWriteEnable(context, GCM_FALSE);
		blend_premul(true);

	}
	RG_STAGE(21);
	rsxSetWriteCommandLabel(context, 70, (gframe_id << 8) | 0x03u);
	/* 3. station dots */
	draw_sprites(dots, ndots);
	{
		static bool logged = false;
		if (!logged && ndots > 0) { logged = true; rg_log("gpu_frame: first dots submitted (%d sprites)", ndots); }
	}

	RG_STAGE(22);
	rsxSetWriteCommandLabel(context, 70, (gframe_id << 8) | 0x04u);
	/* 4. UI layer + dynamic sprites */
	draw_sprites(s, ns);
	rsxSetWriteCommandLabel(context, 70, (gframe_id << 8) | 0x05u);
}
