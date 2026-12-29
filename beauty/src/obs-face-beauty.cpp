/*
 * obs-face-beauty —— OBS 原生「人脸美颜（含瘦脸）」滤镜
 *
 * 流程：
 *   1) 每隔 N 帧把上游画面缩到 320x180 读回 CPU，用 OpenCV YuNet 检测人脸（框 + 5 个关键点）
 *   2) 对检测框做时间平滑（EMA），长时间检测不到就淡出
 *   3) 按检测框在 CPU 上生成一张 64x48 的位移贴图（两颊向脸中轴收缩 = 瘦脸）
 *   4) 渲染时用位移贴图做一次 GPU 采样偏移（瘦脸），并叠加双尺度磨皮 / 美白 / 红润
 *
 * 作者：zenli2026
 */

#include <obs-module.h>
#include <graphics/graphics.h>
#include <graphics/matrix4.h>
#include <graphics/vec2.h>
#include <graphics/vec4.h>
#include <util/platform.h>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/objdetect.hpp>

#include <cmath>
#include <cstdio>
#include <string>

#define PLUGIN_VERSION "1.0.0"

/* 检测用小图尺寸 */
#define DET_W 320
#define DET_H 180
/* 位移贴图尺寸 */
#define DISP_W 64
#define DISP_H 48
/* 位移编码范围（uv 单位） */
#define MAX_SHIFT 0.06f

/* ------------------------------------------------------------------ */
static const char *beauty_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return u8"人脸美颜（瘦脸）";
}

static const char *EFFECT_SRC = R"OBS(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform texture2d disp;

uniform float slim;
uniform float maxShift;
uniform float smoothAmt;
uniform float whiteAmt;
uniform float rosyAmt;
uniform float showBox;
uniform float2 texel;
uniform float4 faceBox;

sampler_state def_sampler {
	Filter   = Linear;
	AddressU = Clamp;
	AddressV = Clamp;
};

struct VertIn {
	float4 pos : POSITION;
	float2 uv  : TEXCOORD0;
};

struct VertOut {
	float4 pos : POSITION;
	float2 uv  : TEXCOORD0;
};

VertOut VS(VertIn v)
{
	VertOut o;
	o.pos = mul(float4(v.pos.xyz, 1.0), ViewProj);
	o.uv = v.uv;
	return o;
}

float3 sampleImg(float2 uv)
{
	return image.Sample(def_sampler, uv).rgb;
}

float skinMask(float3 c)
{
	float y  = dot(c, float3(0.299, 0.587, 0.114));
	float cb = (c.b - y) * 0.564 + 0.5;
	float cr = (c.r - y) * 0.713 + 0.5;
	float m = 1.0;
	m *= smoothstep(0.06, 0.16, y) * (1.0 - smoothstep(0.92, 1.0, y));
	m *= smoothstep(0.26, 0.35, cb) * (1.0 - smoothstep(0.52, 0.60, cb));
	m *= smoothstep(0.49, 0.55, cr) * (1.0 - smoothstep(0.68, 0.75, cr));
	return saturate(m);
}

float4 PS(VertOut v) : TARGET
{
	float2 uv = v.uv;
	float2 wuv = uv;

	if (slim > 0.001) {
		float2 d = (disp.Sample(def_sampler, uv).rg - 0.5) * 2.0 * maxShift;
		wuv = uv + d * slim;
	}

	float3 c = sampleImg(wuv);
	float3 o = c;
	float skin = skinMask(c);

	if (smoothAmt > 0.001) {
		float2 p1 = texel * 2.0;
		float3 b1 = (sampleImg(wuv + float2(p1.x, 0)) + sampleImg(wuv - float2(p1.x, 0)) +
			     sampleImg(wuv + float2(0, p1.y)) + sampleImg(wuv - float2(0, p1.y))) * 0.25;
		float2 p2 = texel * 4.6;
		float3 b2 = (sampleImg(wuv + float2(p2.x, 0)) + sampleImg(wuv - float2(p2.x, 0)) +
			     sampleImg(wuv + float2(0, p2.y)) + sampleImg(wuv - float2(0, p2.y))) * 0.25;
		float3 sm = lerp(b2, b1, 0.55);
		o = lerp(o, sm, smoothAmt * skin * 0.88);
	}

	if (whiteAmt > 0.001) {
		float3 w = o * (1.0 + 0.12 * whiteAmt) + 0.025 * whiteAmt;
		o = lerp(o, w, skin);
	}

	if (rosyAmt > 0.001) {
		o.r = min(1.0, o.r + 0.040 * rosyAmt * skin);
		o.g = min(1.0, o.g + 0.010 * rosyAmt * skin);
	}

	if (showBox > 0.5 && faceBox.z > 0.0001) {
		float2 p = (wuv - faceBox.xy) / max(faceBox.zw, float2(0.00001, 0.00001));
		float e = max(abs(p.x), abs(p.y));
		if (e > 0.96 && e < 1.06)
			o = lerp(o, float3(0.1, 1.0, 0.3), 0.85);
	}

	return float4(saturate(o), 1.0);
}

technique Draw
{
	pass
	{
		vertex_shader = VS(v);
		pixel_shader  = PS(v);
	}
}
)OBS";

/* ---- 临时自检：定位哪种写法让 OBS 着色器解析失败 ---- */
#define FB_TEST1 R"OBS(
uniform float4x4 ViewProj;
uniform texture2d image;
sampler_state def_sampler { Filter = Linear; AddressU = Clamp; AddressV = Clamp; };
struct VertIn { float4 pos : POSITION; float2 uv : TEXCOORD0; };
struct VertOut { float4 pos : POSITION; float2 uv : TEXCOORD0; };
VertOut VS(VertIn v) { VertOut o; o.pos = mul(float4(v.pos.xyz, 1.0), ViewProj); o.uv = v.uv; return o; }
float4 PS(VertOut v) : TARGET { return image.Sample(def_sampler, v.uv); }
technique Draw { pass { vertex_shader = VS(v); pixel_shader = PS(v); } }
)OBS"

#define FB_TEST2 R"OBS(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform texture2d disp;
uniform float4 faceBox;
sampler_state def_sampler { Filter = Linear; AddressU = Clamp; AddressV = Clamp; };
struct VertIn { float4 pos : POSITION; float2 uv : TEXCOORD0; };
struct VertOut { float4 pos : POSITION; float2 uv : TEXCOORD0; };
VertOut VS(VertIn v) { VertOut o; o.pos = mul(float4(v.pos.xyz, 1.0), ViewProj); o.uv = v.uv; return o; }
float3 sampleImg(float2 uv) { return image.Sample(def_sampler, uv).rgb; }
float skinMask(float3 c)
{
	float y = dot(c, float3(0.299, 0.587, 0.114));
	float cb = (c.b - y) * 0.564 + 0.5;
	float cr = (c.r - y) * 0.713 + 0.5;
	float m = 1.0;
	m *= smoothstep(0.06, 0.16, y) * (1.0 - smoothstep(0.92, 1.0, y));
	m *= smoothstep(0.26, 0.35, cb) * (1.0 - smoothstep(0.52, 0.60, cb));
	return saturate(m);
}
float4 PS(VertOut v) : TARGET { return float4(sampleImg(v.uv) * skinMask(sampleImg(v.uv)), 1.0); }
technique Draw { pass { vertex_shader = VS(v); pixel_shader = PS(v); } }
)OBS"

#define FB_TEST3 R"OBS(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform texture2d disp;
uniform float slim;
uniform float maxShift;
uniform float showBox;
uniform float4 faceBox;
sampler_state def_sampler { Filter = Linear; AddressU = Clamp; AddressV = Clamp; };
struct VertIn { float4 pos : POSITION; float2 uv : TEXCOORD0; };
struct VertOut { float4 pos : POSITION; float2 uv : TEXCOORD0; };
VertOut VS(VertIn v) { VertOut o; o.pos = mul(float4(v.pos.xyz, 1.0), ViewProj); o.uv = v.uv; return o; }
float4 PS(VertOut v) : TARGET
{
	float2 uv = v.uv;
	float2 wuv = uv;
	if (slim > 0.001) {
		float2 d = (disp.Sample(def_sampler, uv).rg - 0.5) * 2.0 * maxShift;
		wuv = uv + d * slim;
	}
	float3 o = image.Sample(def_sampler, wuv).rgb;
	if (showBox > 0.5 && faceBox.z > 0.0001) {
		float2 p = (wuv - faceBox.xy) / max(faceBox.zw, float2(0.00001, 0.00001));
		float e = max(abs(p.x), abs(p.y));
		if (e > 0.96 && e < 1.06)
			o = lerp(o, float3(0.1, 1.0, 0.3), 0.85);
	}
	return float4(saturate(o), 1.0);
}
technique Draw { pass { vertex_shader = VS(v); pixel_shader = PS(v); } }
)OBS"

static void fb_selftest(void)
{
	const struct {
		const char *tag;
		const char *src;
	} tests[] = {{"T1-minimal", FB_TEST1}, {"T2-func", FB_TEST2},
		     {"T3-branch", FB_TEST3}};
	obs_enter_graphics();
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		char *err = nullptr;
		gs_effect_t *eff = gs_effect_create(tests[i].src, "selftest.effect", &err);
		blog(LOG_INFO, "[face-beauty] selftest %s: %s %s", tests[i].tag,
		     eff ? "OK" : "FAIL", err ? err : "");
		if (eff)
			gs_effect_destroy(eff);
		bfree(err);
	}
	obs_leave_graphics();
}

/* ------------------------------------------------------------------ */
struct beauty_filter {
	obs_source_t *context;

	gs_effect_t *effect;
	gs_eparam_t *p_slim;
	gs_eparam_t *p_maxshift;
	gs_eparam_t *p_smooth;
	gs_eparam_t *p_white;
	gs_eparam_t *p_rosy;
	gs_eparam_t *p_showbox;
	gs_eparam_t *p_texel;
	gs_eparam_t *p_facebox;
	gs_eparam_t *p_disp;

	gs_texture_t *disp_tex;
	uint8_t disp_pixels[DISP_W * DISP_H * 4];

	gs_texrender_t *small_tr;
	gs_stagesurf_t *stage;
	bool reading;

	cv::Ptr<cv::FaceDetectorYN> det;
	bool det_ok;

	int frame_idx;
	int interval;
	float follow;

	float slim;
	float smooth_amt;
	float white_amt;
	float rosy_amt;
	bool showbox;

	bool have_face;
	float cx, cy, fw, fh; /* 归一化 */
	int64_t last_face_ns;
	int log_budget;
	int dbg_left;
	bool dumped;
};

/* 生成一张全 0.5（无位移）的贴图 */
static void disp_clear(struct beauty_filter *f)
{
	for (int i = 0; i < DISP_W * DISP_H; i++) {
		f->disp_pixels[i * 4 + 0] = 128;
		f->disp_pixels[i * 4 + 1] = 128;
		f->disp_pixels[i * 4 + 2] = 128;
		f->disp_pixels[i * 4 + 3] = 255;
	}
}

/* 按当前人脸位置生成位移贴图：两颊向中轴收，下颌略上提 */
static void disp_build(struct beauty_filter *f)
{
	const float inv = 1.0f / (2.0f * MAX_SHIFT);

	if (!f->have_face || f->slim <= 0.0001f) {
		disp_clear(f);
		return;
	}

	const float fx = f->cx, fy = f->cy, hw = f->fw * 0.5f, hh = f->fh * 0.5f;

	for (int y = 0; y < DISP_H; y++) {
		float v = ((float)y + 0.5f) / (float)DISP_H;
		for (int x = 0; x < DISP_W; x++) {
			float u = ((float)x + 0.5f) / (float)DISP_W;
			float ox = 0.0f, oy = 0.0f;

			for (int side = -1; side <= 1; side += 2) {
				float px = fx + (float)side * 0.30f * f->fw;
				float py = fy + 0.20f * f->fh;

				float nx = (u - px) / (0.34f * f->fw + 1e-5f);
				float ny = (v - py) / (0.30f * f->fh + 1e-5f);
				float d2 = nx * nx + ny * ny;
				if (d2 > 4.0f)
					continue;

				float w = expf(-d2 * 2.1f);
				/* 左颊(+x 方向为右)向右拉 = 脸更窄 */
				ox += w * (float)(-side) * 0.030f;
				/* 下颌轻微上提，做出 V 脸 */
				oy += w * 0.0045f;
			}

			int idx = (y * DISP_W + x) * 4;
			float r = 0.5f + ox * inv;
			float g = 0.5f + oy * inv;
			r = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
			g = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
			f->disp_pixels[idx + 0] = (uint8_t)(r * 255.0f);
			f->disp_pixels[idx + 1] = (uint8_t)(g * 255.0f);
			f->disp_pixels[idx + 2] = 128;
			f->disp_pixels[idx + 3] = 255;
		}
	}
}

/* 用 OpenCV 在 320x180 小图上检测最大的人脸 */
static bool detect_face(struct beauty_filter *f, const uint8_t *bgra,
			uint32_t linesize, uint32_t w, uint32_t h,
			float *out_cx, float *out_cy, float *out_w,
			float *out_h)
{
	if (!f->det_ok || !f->det)
		return false;

	cv::Mat rgba((int)h, (int)w, CV_8UC4, (void *)bgra, linesize);
	cv::Mat bgr;
	cv::cvtColor(rgba, bgr, cv::COLOR_RGBA2BGR);

	cv::Mat faces;
	try {
		f->det->setInputSize(cv::Size((int)w, (int)h));
		f->det->detect(bgr, faces);
	} catch (cv::Exception &e) {
		blog(LOG_WARNING, "[face-beauty] 检测异常: %s", e.what());
		return false;
	}

	if (f->dbg_left > 0) {
		f->dbg_left--;
		blog(LOG_INFO, "[face-beauty] dbg detect 输入 %dx%d rows=%d", (int)w,
		     (int)h, faces.rows);
	}

	if (faces.rows <= 0)
		return false;
	int best = 0;
	float best_area = 0.0f;
	for (int i = 0; i < faces.rows; i++) {
		float fw = faces.at<float>(i, 2);
		float fh = faces.at<float>(i, 3);
		float a = fw * fh;
		if (a > best_area) {
			best_area = a;
			best = i;
		}
	}

	float x = faces.at<float>(best, 0);
	float y = faces.at<float>(best, 1);
	float fw = faces.at<float>(best, 2);
	float fh = faces.at<float>(best, 3);

	*out_cx = (x + fw * 0.5f) / (float)w;
	*out_cy = (y + fh * 0.5f) / (float)h;
	*out_w = fw / (float)w;
	*out_h = fh / (float)h;
	return true;
}

/* ------------------------------------------------------------------ */
static void beauty_update(void *data, obs_data_t *settings);

static void *beauty_create(obs_data_t *settings, obs_source_t *source)
{
	struct beauty_filter *f = new beauty_filter();
	f->context = source;

	fb_selftest();

	char *errors = nullptr;
	obs_enter_graphics();
	f->effect = gs_effect_create(EFFECT_SRC, "face_beauty.effect", &errors);
	obs_leave_graphics();
	if (!f->effect) {
		blog(LOG_ERROR, "[face-beauty] 着色器编译失败: %s",
		     errors ? errors : "(无信息)");
		bfree(errors);
		delete f;
		return nullptr;
	}
	bfree(errors);

	f->p_slim = gs_effect_get_param_by_name(f->effect, "slim");
	f->p_maxshift = gs_effect_get_param_by_name(f->effect, "maxShift");
	f->p_smooth = gs_effect_get_param_by_name(f->effect, "smoothAmt");
	f->p_white = gs_effect_get_param_by_name(f->effect, "whiteAmt");
	f->p_rosy = gs_effect_get_param_by_name(f->effect, "rosyAmt");
	f->p_showbox = gs_effect_get_param_by_name(f->effect, "showBox");
	f->p_texel = gs_effect_get_param_by_name(f->effect, "texel");
	f->p_facebox = gs_effect_get_param_by_name(f->effect, "faceBox");
	f->p_disp = gs_effect_get_param_by_name(f->effect, "disp");

	obs_enter_graphics();
	f->disp_tex = gs_texture_create(DISP_W, DISP_H, GS_RGBA, 1, nullptr,
					GS_DYNAMIC);
	disp_clear(f);
	gs_texture_set_image(f->disp_tex, f->disp_pixels, DISP_W * 4, false);

	f->small_tr = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	f->stage = gs_stagesurface_create(DET_W, DET_H, GS_RGBA);
	obs_leave_graphics();

	/* 人脸模型 */
	char *model_path = obs_module_file("face_detection_yunet_2023mar.onnx");
	if (model_path) {
		try {
			f->det = cv::FaceDetectorYN::create(model_path, "",
							    cv::Size(DET_W, DET_H),
							    0.6f, 0.3f, 500);
			f->det_ok = !f->det.empty();
		} catch (cv::Exception &e) {
			f->det_ok = false;
			blog(LOG_ERROR,
			     "[face-beauty] 人脸模型加载失败: %s", e.what());
		}
		bfree(model_path);
	}

	f->frame_idx = 0;
	f->log_budget = 3;
	f->dbg_left = 5;
	f->dumped = false;
	f->last_face_ns = 0;

	beauty_update(f, settings);
	blog(LOG_INFO,
	     "[face-beauty] 滤镜已创建（模型 %s，v%s）",
	     f->det_ok ? "已加载" : "缺失/失败", PLUGIN_VERSION);
	return f;
}

static void beauty_destroy(void *data)
{
	struct beauty_filter *f = (struct beauty_filter *)data;
	if (!f)
		return;

	f->det.reset();

	obs_enter_graphics();
	if (f->stage)
		gs_stagesurface_destroy(f->stage);
	if (f->small_tr)
		gs_texrender_destroy(f->small_tr);
	if (f->disp_tex)
		gs_texture_destroy(f->disp_tex);
	if (f->effect)
		gs_effect_destroy(f->effect);
	obs_leave_graphics();

	delete f;
}

static void beauty_update(void *data, obs_data_t *settings)
{
	struct beauty_filter *f = (struct beauty_filter *)data;

	f->slim = (float)obs_data_get_double(settings, "slim") / 100.0f;
	f->smooth_amt = (float)obs_data_get_double(settings, "smooth") / 100.0f;
	f->white_amt = (float)obs_data_get_double(settings, "white") / 100.0f;
	f->rosy_amt = (float)obs_data_get_double(settings, "rosy") / 100.0f;
	f->showbox = obs_data_get_bool(settings, "show_box");
	f->interval = (int)obs_data_get_int(settings, "interval");
	if (f->interval < 1)
		f->interval = 1;
	f->follow = (float)obs_data_get_double(settings, "follow") / 100.0f;
	if (f->follow < 0.05f)
		f->follow = 0.05f;
}

static void beauty_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_double(settings, "slim", 40.0);
	obs_data_set_default_double(settings, "smooth", 35.0);
	obs_data_set_default_double(settings, "white", 15.0);
	obs_data_set_default_double(settings, "rosy", 10.0);
	obs_data_set_default_int(settings, "interval", 5);
	obs_data_set_default_double(settings, "follow", 60.0);
	obs_data_set_default_bool(settings, "show_box", false);
}

static obs_properties_t *beauty_get_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *p = obs_properties_create();

	obs_properties_add_float_slider(p, "slim",
					u8"瘦脸强度", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "smooth",
					u8"磨皮",
					0.0, 100.0, 1.0);
	obs_properties_add_float_slider(p, "white",
					u8"美白", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "rosy",
					u8"红润", 0.0,
					100.0, 1.0);

	obs_properties_add_int(p, "interval",
			       u8"人脸检测间隔（帧）", 1, 15, 1);
	obs_properties_add_float_slider(p, "follow",
					u8"跟随速度", 5.0,
					100.0, 1.0);
	obs_properties_add_bool(p, "show_box",
				u8"显示检测框（调试）");

	obs_properties_add_text(p, "hint",
				u8"瘦脸靠自动检测人脸，检测不到时只做磨皮/美白。",
				OBS_TEXT_INFO);
	return p;
}

/* 读回小图 → 检测 */
static void do_detect(struct beauty_filter *f, obs_source_t *target,
		      uint32_t bw, uint32_t bh)
{
	if (!f->small_tr || !f->stage || !f->det_ok)
		return;

	f->reading = true;
	gs_texrender_reset(f->small_tr);
	if (gs_texrender_begin(f->small_tr, DET_W, DET_H)) {
		struct vec4 clear_color;
		vec4_zero(&clear_color);
		gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
		gs_matrix_push();
		gs_matrix_identity();
		gs_ortho(0.0f, (float)bw, 0.0f, (float)bh, -100.0f, 100.0f);
		/* 直接渲染源本体：不能用 obs_source_video_render，
		   否则会重入滤镜链导致读回全黑 */
		obs_source_t *parent = obs_filter_get_parent(f->context);
		const uint32_t pflags = parent ? obs_source_get_output_flags(parent) : 0;
		if (target == parent &&
		    (pflags & (OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_ASYNC)) == 0)
			obs_source_default_render(target);
		else
			obs_source_video_render(target);
		gs_matrix_pop();
		gs_texrender_end(f->small_tr);
	}
	f->reading = false;

	gs_stage_texture(f->stage, gs_texrender_get_texture(f->small_tr));

	uint8_t *data = nullptr;
	uint32_t linesize = 0;
	if (!gs_stagesurface_map(f->stage, &data, &linesize))
		return;

	float ncx = 0.0f, ncy = 0.0f, nw = 0.0f, nh = 0.0f;
	bool got = detect_face(f, data, linesize, DET_W, DET_H, &ncx, &ncy,
			       &nw, &nh);
	if (!f->dumped && data) {
		f->dumped = true;
		FILE *fp = fopen("C:\\Users\\Public\\fbdet.ppm", "wb");
		if (fp) {
			fprintf(fp, "P6\n%d %d\n255\n", DET_W, DET_H);
			for (uint32_t y = 0; y < DET_H; y++) {
				const uint8_t *row = data + (size_t)y * linesize;
				for (uint32_t x = 0; x < DET_W; x++) {
					fputc(row[x * 4 + 0], fp);
					fputc(row[x * 4 + 1], fp);
					fputc(row[x * 4 + 2], fp);
				}
			}
			fclose(fp);
		}
		blog(LOG_INFO, "[face-beauty] dbg dump ppm linesize=%u", linesize);
	}
	gs_stagesurface_unmap(f->stage);

	/* dbg: 用纯白 sprite 测读回通路 */
	if (f->dbg_left >= 5) {
		gs_texrender_reset(f->small_tr);
		if (gs_texrender_begin(f->small_tr, DET_W, DET_H)) {
			struct vec4 cc;
			vec4_set(&cc, 0.0f, 0.0f, 0.0f, 1.0f);
			gs_clear(GS_CLEAR_COLOR, &cc, 0.0f, 0);
			gs_matrix_push();
			gs_matrix_identity();
			gs_ortho(0.0f, (float)DET_W, 0.0f, (float)DET_H, -100.0f, 100.0f);
			gs_draw_sprite(nullptr, 0, DET_W, DET_H);
			gs_matrix_pop();
			gs_texrender_end(f->small_tr);
		}
		gs_stage_texture(f->stage, gs_texrender_get_texture(f->small_tr));
		uint8_t *d2 = nullptr;
		uint32_t ls2 = 0;
		if (gs_stagesurface_map(f->stage, &d2, &ls2)) {
			FILE *fp = fopen("C:\\Users\\Public\\fbdet2.ppm", "wb");
			if (fp) {
				fprintf(fp, "P6\n%d %d\n255\n", DET_W, DET_H);
				for (uint32_t y = 0; y < DET_H; y++) {
					const uint8_t *row = d2 + (size_t)y * ls2;
					for (uint32_t x = 0; x < DET_W; x++) {
						fputc(row[x * 4 + 0], fp);
						fputc(row[x * 4 + 1], fp);
						fputc(row[x * 4 + 2], fp);
					}
				}
				fclose(fp);
			}
			gs_stagesurface_unmap(f->stage);
		}
	}

	int64_t now = os_gettime_ns();

	if (got) {
		if (!f->have_face) {
			f->cx = ncx;
			f->cy = ncy;
			f->fw = nw;
			f->fh = nh;
			f->have_face = true;
		} else {
			float a = f->follow;
			f->cx += (ncx - f->cx) * a;
			f->cy += (ncy - f->cy) * a;
			f->fw += (nw - f->fw) * a;
			f->fh += (nh - f->fh) * a;
		}
		f->last_face_ns = now;
		if (f->log_budget > 0) {
			f->log_budget--;
			blog(LOG_INFO,
			     "[face-beauty] 检测到人脸 box=(%.3f,%.3f) 尺寸=(%.3f,%.3f)",
			     f->cx, f->cy, f->fw, f->fh);
		}
	} else {
		/* 超过 1.2 秒没检测到就停用瘦脸 */
		if (f->have_face && (now - f->last_face_ns) > 1200000000LL) {
			f->have_face = false;
			blog(LOG_DEBUG, "[face-beauty] 人脸丢失，瘦脸暂停");
		}
	}
}

/* ------------------------------------------------------------------ */
static void beauty_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct beauty_filter *f = (struct beauty_filter *)data;

	if (f->reading)
		return;

	obs_source_t *target = obs_filter_get_target(f->context);
	if (!target || !f->effect)
		return;

	const uint32_t bw = obs_source_get_base_width(target);
	const uint32_t bh = obs_source_get_base_height(target);
	if (!bw || !bh)
		return;

	/* 每 N 帧检测一次 */
	if ((f->frame_idx++ % f->interval) == 0)
		do_detect(f, target, bw, bh);

	disp_build(f);
	gs_texture_set_image(f->disp_tex, f->disp_pixels, DISP_W * 4, false);

	if (!obs_source_process_filter_begin(f->context, GS_RGBA,
					     OBS_ALLOW_DIRECT_RENDERING))
		return;

	struct vec2 texel;
	vec2_set(&texel, 1.0f / (float)bw, 1.0f / (float)bh);
	struct vec4 face;
	vec4_set(&face, f->cx, f->cy, f->have_face ? f->fw * 0.5f : 0.0f,
		 f->have_face ? f->fh * 0.5f : 0.0f);

	gs_effect_set_texture(f->p_disp, f->disp_tex);
	gs_effect_set_float(f->p_slim, f->slim);
	gs_effect_set_float(f->p_maxshift, MAX_SHIFT);
	gs_effect_set_float(f->p_smooth, f->smooth_amt);
	gs_effect_set_float(f->p_white, f->white_amt);
	gs_effect_set_float(f->p_rosy, f->rosy_amt);
	gs_effect_set_float(f->p_showbox, f->showbox ? 1.0f : 0.0f);
	gs_effect_set_vec2(f->p_texel, &texel);
	gs_effect_set_vec4(f->p_facebox, &face);

	obs_source_process_filter_end(f->context, f->effect, bw, bh);
}

static void beauty_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(seconds);
}

static void beauty_filter_add(void *data, obs_source_t *source)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(source);
}

static void beauty_filter_remove(void *data, obs_source_t *source)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(source);
}

/* ------------------------------------------------------------------ */
OBS_DECLARE_MODULE()

struct obs_source_info face_beauty_info = {};

bool obs_module_load(void)
{
	face_beauty_info.id = "face_beauty_filter";
	face_beauty_info.type = OBS_SOURCE_TYPE_FILTER;
	face_beauty_info.output_flags = OBS_SOURCE_VIDEO;
	face_beauty_info.get_name = beauty_get_name;
	face_beauty_info.create = beauty_create;
	face_beauty_info.destroy = beauty_destroy;
	face_beauty_info.update = beauty_update;
	face_beauty_info.get_defaults = beauty_get_defaults;
	face_beauty_info.get_properties = beauty_get_properties;
	face_beauty_info.video_render = beauty_render;
	face_beauty_info.video_tick = beauty_video_tick;
	face_beauty_info.filter_add = beauty_filter_add;
	face_beauty_info.filter_remove = beauty_filter_remove;

	obs_register_source(&face_beauty_info);
	blog(LOG_INFO, "[face-beauty] 人脸美颜滤镜已加载 (v%s)",
	     PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	blog(LOG_INFO, "[face-beauty] 插件已卸载");
}
