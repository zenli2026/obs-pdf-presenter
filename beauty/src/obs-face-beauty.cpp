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

#define PLUGIN_VERSION "1.0.10"

/* 检测用小图尺寸 */
#define DET_W 320
#define DET_H 180
/* 位移贴图尺寸 */
#define DISP_W 192
#define DISP_H 108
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

uniform float4 eyeL;    /* xy 中心, z 半径x, w 半径y（uv 单位） */
uniform float4 eyeR;
uniform float4 nose;    /* xy 中心, z 半径x, w 半径y */
uniform float4 mouth;
uniform float eyeAmt;
uniform float noseAmt;
uniform float mouthAmt;
uniform float lipAmt;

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
	m *= smoothstep(0.03, 0.12, y) * (1.0 - smoothstep(0.92, 1.0, y));
	m *= smoothstep(0.24, 0.33, cb) * (1.0 - smoothstep(0.54, 0.62, cb));
	m *= smoothstep(0.47, 0.54, cr) * (1.0 - smoothstep(0.70, 0.78, cr));
	return saturate(m);
}

/* 保边磨皮采样：颜色相近的邻居才参与平均，颜色差别大的（眼睛、嘴唇、
   眉毛、鼻翼边）权重自动趋近 0，所以磨得重也不会把五官糊掉 */
float3 bilatTap(float2 uv, float3 c0, float2 r, float sigma)
{
	float2 d1 = r;
	float2 d2 = r * 0.7071;

	float3 s0 = sampleImg(uv + float2( d1.x, 0.0));
	float3 s1 = sampleImg(uv + float2(-d1.x, 0.0));
	float3 s2 = sampleImg(uv + float2(0.0,  d1.y));
	float3 s3 = sampleImg(uv + float2(0.0, -d1.y));
	float3 s4 = sampleImg(uv + float2( d2.x,  d2.y));
	float3 s5 = sampleImg(uv + float2(-d2.x,  d2.y));
	float3 s6 = sampleImg(uv + float2( d2.x, -d2.y));
	float3 s7 = sampleImg(uv + float2(-d2.x, -d2.y));

	float inv2 = 1.0 / max(sigma * sigma, 1e-6);

	float w0 = exp(-dot(s0 - c0, s0 - c0) * inv2) * 0.90;
	float w1 = exp(-dot(s1 - c0, s1 - c0) * inv2) * 0.90;
	float w2 = exp(-dot(s2 - c0, s2 - c0) * inv2) * 0.90;
	float w3 = exp(-dot(s3 - c0, s3 - c0) * inv2) * 0.90;
	float w4 = exp(-dot(s4 - c0, s4 - c0) * inv2) * 0.55;
	float w5 = exp(-dot(s5 - c0, s5 - c0) * inv2) * 0.55;
	float w6 = exp(-dot(s6 - c0, s6 - c0) * inv2) * 0.55;
	float w7 = exp(-dot(s7 - c0, s7 - c0) * inv2) * 0.55;

	float3 acc = c0 + s0 * w0 + s1 * w1 + s2 * w2 + s3 * w3 +
		     s4 * w4 + s5 * w5 + s6 * w6 + s7 * w7;
	float wsum = 1.0 + w0 + w1 + w2 + w3 + w4 + w5 + w6 + w7;
	return acc / wsum;
}

/* 以 c 为中心做局部放大（大眼睛）：amt>0 放大 */
float2 zoomAt(float2 uv, float2 c, float2 r, float amt)
{
	float2 d = uv - c;
	float2 n = d / max(r, float2(0.00001, 0.00001));
	float dist = length(n);
	float w = 1.0 - smoothstep(0.15, 1.0, dist);
	return c + d * (1.0 - amt * w);
}

/* 以 c 为中心横向收窄（鼻子、嘴宽）：amt>0 变窄 */
float2 pinchX(float2 uv, float2 c, float2 r, float amt)
{
	float2 d = uv - c;
	float2 n = d / max(r, float2(0.00001, 0.00001));
	float dist = length(n);
	float w = 1.0 - smoothstep(0.15, 1.0, dist);
	return float2(c.x + d.x * (1.0 + amt * w), uv.y);
}

/* 以 c 为中心纵向收窄（唇厚）：amt>0 变薄 */
float2 pinchY(float2 uv, float2 c, float2 r, float amt)
{
	float2 d = uv - c;
	float2 n = d / max(r, float2(0.00001, 0.00001));
	float dist = length(n);
	float w = 1.0 - smoothstep(0.10, 1.0, dist);
	return float2(uv.x, c.y + d.y * (1.0 + amt * w));
}

float4 PS(VertOut v) : TARGET
{
	float2 uv = v.uv;
	float2 wuv = uv;

	if (slim > 0.001) {
		float2 d = (disp.Sample(def_sampler, uv).rg - 0.5) * 2.0 * maxShift;
		wuv = uv + d * slim;
	}

	/* 大眼睛：围绕两个眼部中心局部放大 */
	if (eyeAmt > 0.001) {
		wuv = zoomAt(wuv, eyeL.xy, eyeL.zw, eyeAmt * 0.55);
		wuv = zoomAt(wuv, eyeR.xy, eyeR.zw, eyeAmt * 0.55);
	}

	/* 鼻翼收窄 */
	if (noseAmt > 0.001)
		wuv = pinchX(wuv, nose.xy, nose.zw, noseAmt * 0.38);

	/* 嘴宽收窄 + 唇厚变薄 */
	if (mouthAmt > 0.001)
		wuv = pinchX(wuv, mouth.xy, mouth.zw, mouthAmt * 0.34);
	if (lipAmt > 0.001)
		wuv = pinchY(wuv, mouth.xy, mouth.zw, lipAmt * 0.42);

	float3 c = sampleImg(wuv);
	float3 o = c;
	float skin = skinMask(c);

	if (smoothAmt > 0.001) {
		/* 暗部自适应：暗的地方噪点更明显，加大半径与颜色容差 */
		float lum = dot(c, float3(0.299, 0.587, 0.114));
		float dark = saturate(1.0 - lum * 1.6);
		float rscale = 1.0 + 0.85 * dark;
		float sscale = 1.0 + 1.25 * dark;

		float2 p1 = texel * 3.0 * rscale;
		float3 b1 = (sampleImg(wuv + float2(p1.x, 0)) + sampleImg(wuv - float2(p1.x, 0)) +
			     sampleImg(wuv + float2(0, p1.y)) + sampleImg(wuv - float2(0, p1.y))) * 0.25;
		float3 b3 = bilatTap(wuv, c, texel * 8.0 * rscale, 0.12 * sscale);
		float2 p2 = texel * 4.2 * rscale;
		float3 b2 = (sampleImg(wuv + float2(p2.x, 0)) + sampleImg(wuv - float2(p2.x, 0)) +
			     sampleImg(wuv + float2(0, p2.y)) + sampleImg(wuv - float2(0, p2.y))) * 0.25;
		float3 sm = lerp(lerp(b1, b2, 0.55), b3, 0.55);

		/* 频率分离：把细节（眼睛、睫毛、嘴唇边缘、鼻翼）按比例加回来 */
		float3 detail = c - sm;
		float dm = max(max(abs(detail.r), abs(detail.g)), abs(detail.b));
		float protect = 1.0 - smoothstep(0.06, 0.20, dm);

		float amt = smoothAmt * skin * protect * 2.6;
		o = lerp(o, sm + detail * 0.50, saturate(amt));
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
	gs_eparam_t *p_eyeL;
	gs_eparam_t *p_eyeR;
	gs_eparam_t *p_nose;
	gs_eparam_t *p_mouth;
	gs_eparam_t *p_eyeamt;
	gs_eparam_t *p_noseamt;
	gs_eparam_t *p_mouthamt;
	gs_eparam_t *p_lipamt;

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
	int preset;      /* 0 自然 / 1 精致V / 2 强力V / 3 自定义 */
	float cheek;     /* 颧骨段收窄 0~1.5 */
	float jaw;       /* 下颌段收窄 0~1.5 */
	float chin;      /* 下巴上提 0~1.5 */
	float forehead;  /* 额头收窄 0~1.5 */
	float small_face;/* 整脸收窄（小脸）0~1.5 */
	float fh_pos;    /* 额头带中心（脸的半高单位） */
	float cheek_pos; /* 颧骨带中心 */
	float jaw_pos;   /* 下颌带中心 */
	float chin_pos;  /* 提下巴带中心 */
	float inner;     /* 内侧（鼻子）不动区半宽 0~1 */
	float small_scope; /* 小脸椭圆范围倍数 */
	float box_y;     /* 检测框纵向偏移（占框高的比例） */
	float box_h;     /* 检测框高度缩放 */
	float box_w;     /* 检测框宽度缩放 */

	/* 五官：0~1 强度 */
	float big_eyes;
	float nose_slim;
	float mouth_slim;
	float lip_thin;

	/* 五官关键点：存「相对人脸框的偏移」（以框宽/高为单位），
	   这样镜头带动整个人脸平移时不会引入抖动 */
	float lm_off[10];  /* 右眼, 左眼, 鼻尖, 右嘴角, 左嘴角 */
	float lm_toff[10]; /* 目标值 */
	bool have_lm;
	bool showbox;

	bool have_face;
	float cx, cy, fw, fh; /* 每帧缓动后的框（归一化） */
	float tcx, tcy, tfw, tfh; /* 检测输出的目标框 */
	float face_w;      /* 生效权重 0~1，逐帧缓动 */
	float target_w;    /* 目标权重 */
	int64_t last_face_ns;
	int64_t last_anim_ns;
	int log_budget;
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

/* 按当前人脸位置生成位移贴图：
 *   - 横向分「颧骨段 / 下颌段」两段控制，各自可调，越靠颊边收得越多，
 *     中线完全不动，用平滑钟形衰减避免硬折痕
 *   - 纵向：下巴上提（V 形），只在脸的下半部生效
 *   - 位移量以「脸的半宽/半高」为单位，跟脸的大小无关
 */
static inline float fb_clamp01(float v)
{
	return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline float fb_sstep(float e0, float e1, float x)
{
	float t = fb_clamp01((x - e0) / (e1 - e0 + 1e-6f));
	return t * t * (3.0f - 2.0f * t);
}

/* 一段纵向作用带：中心 c，半宽 hw，两侧柔和过渡 soft（都以脸的半高为单位） */
static inline float fb_band(float dy, float c, float hw, float soft)
{
	float a = fb_sstep(c - hw - soft, c - hw, dy);
	float b = 1.0f - fb_sstep(c + hw, c + hw + soft, dy);
	return a * b;
}

static void disp_build(struct beauty_filter *f)
{
	const float inv = 1.0f / (2.0f * MAX_SHIFT);

	if (!f->have_face || f->slim <= 0.0001f || f->face_w <= 0.0001f) {
		disp_clear(f);
		return;
	}

	/* 检测框可微调：纵向偏移（对齐眉眼/下巴）、高度缩放、宽度缩放 */
	const float fy = f->cy + f->box_y * f->fh;
	const float fx = f->cx;
	const float hw = f->fw * 0.5f * f->box_w;
	const float hh = f->fh * 0.5f * f->box_h;
	if (hw < 1e-4f || hh < 1e-4f) {
		disp_clear(f);
		return;
	}
	const float weight = f->slim * f->face_w;

	for (int y = 0; y < DISP_H; y++) {
		float v = ((float)y + 0.5f) / (float)DISP_H;
		float dy = (v - fy) / hh; /* -1=脸框上沿 0=脸中 1=下巴 */

		/* 四段作用带，中心与强度都可调，重叠处权重相加，保证连续 */
		float wfh = fb_band(dy, f->fh_pos, 0.26f, 0.24f) * f->forehead;
		float wck = fb_band(dy, f->cheek_pos, 0.30f, 0.26f) * f->cheek;
		float wjw = fb_band(dy, f->jaw_pos, 0.30f, 0.26f) * f->jaw;
		float wv = wfh + wck + wjw;

		/* 下巴上提单独一路 */
		float wchin = fb_band(dy, f->chin_pos, 0.20f, 0.26f) * f->chin;

		for (int x = 0; x < DISP_W; x++) {
			float u = ((float)x + 0.5f) / (float)DISP_W;
			float dx = (u - fx) / hw; /* -1~1 是脸的宽度范围 */
			float ox = 0.0f, oy = 0.0f;

			/* 整脸收窄（小脸）：以脸为中心的椭圆权重 */
			float wsm = 0.0f;
			if (f->small_face > 0.0001f) {
				float rx = 1.15f * f->small_scope;
				float ry = 1.55f * f->small_scope;
				float rf = sqrtf(dx * dx / (rx * rx) +
						 dy * dy / (ry * ry));
				wsm = (1.0f - fb_sstep(0.72f, 1.12f, rf)) *
				      f->small_face;
			}

			float wvt = wv + wsm;

			if ((wvt > 0.0001f || wchin > 0.0001f) && dx > -2.4f &&
			    dx < 2.4f) {
				float ax = dx < 0.0f ? -dx : dx;
				/* 外侧平滑收尾 */
				float wx = 1.0f - ax * 0.5f; /* 到 2.0 处为 0 */
				wx = wx > 0.0f ? wx * wx : 0.0f;
				/* 内侧保护：鼻子/人中所在一小段完全不动 */
				float wp = fb_sstep(f->inner, f->inner + 0.30f, ax);

				float w = wvt * wx * wp * weight;
				/* 采样位移为正 → 画面内容朝中轴内收（右侧取正、左侧取负） */
				ox = dx * 1.3f * w * ax * hw;
				if (ox > 0.045f)
					ox = 0.045f;
				if (ox < -0.045f)
					ox = -0.045f;

				/* 下巴上提 */
				if (wchin > 0.0001f) {
					oy = 0.10f * wchin * wx * weight * hh;
					if (oy > 0.020f)
						oy = 0.020f;
				}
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
			float *out_h, float *out_lm)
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

	/* YuNet 输出 5 个关键点：右眼、左眼、鼻尖、右嘴角、左嘴角 */
	if (out_lm && faces.cols >= 14) {
		for (int i = 0; i < 5; i++) {
			out_lm[i * 2 + 0] =
				faces.at<float>(best, 4 + i * 2) / (float)w;
			out_lm[i * 2 + 1] =
				faces.at<float>(best, 5 + i * 2) / (float)h;
		}
	}
	return true;
}

/* ------------------------------------------------------------------ */
static void beauty_update(void *data, obs_data_t *settings);

static void *beauty_create(obs_data_t *settings, obs_source_t *source)
{
	struct beauty_filter *f = new beauty_filter();
	f->context = source;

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
	f->p_eyeL = gs_effect_get_param_by_name(f->effect, "eyeL");
	f->p_eyeR = gs_effect_get_param_by_name(f->effect, "eyeR");
	f->p_nose = gs_effect_get_param_by_name(f->effect, "nose");
	f->p_mouth = gs_effect_get_param_by_name(f->effect, "mouth");
	f->p_eyeamt = gs_effect_get_param_by_name(f->effect, "eyeAmt");
	f->p_noseamt = gs_effect_get_param_by_name(f->effect, "noseAmt");
	f->p_mouthamt = gs_effect_get_param_by_name(f->effect, "mouthAmt");
	f->p_lipamt = gs_effect_get_param_by_name(f->effect, "lipAmt");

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
	f->last_face_ns = 0;
	f->last_anim_ns = 0;
	f->face_w = 0.0f;
	f->target_w = 0.0f;
	f->have_face = false;
	f->have_lm = false;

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

	f->preset = (int)obs_data_get_int(settings, "preset");
	f->cheek = (float)obs_data_get_double(settings, "cheek") / 100.0f;
	f->jaw = (float)obs_data_get_double(settings, "jaw") / 100.0f;
	f->chin = (float)obs_data_get_double(settings, "chin") / 100.0f;
	f->forehead = (float)obs_data_get_double(settings, "forehead") / 100.0f;
	f->small_face = (float)obs_data_get_double(settings, "small_face") / 100.0f;

	/* 位置：滑杆 0~100 表示「从发际线到下巴」的纵向位置，50 约等于脸中 */
	f->fh_pos = ((float)obs_data_get_double(settings, "fh_pos") - 50.0f) /
		    50.0f;
	f->cheek_pos =
		((float)obs_data_get_double(settings, "cheek_pos") - 50.0f) / 50.0f;
	f->jaw_pos =
		((float)obs_data_get_double(settings, "jaw_pos") - 50.0f) / 50.0f;
	f->chin_pos = ((float)obs_data_get_double(settings, "chin_pos") - 50.0f) /
		      50.0f;

	f->inner = (float)obs_data_get_double(settings, "inner") / 100.0f;
	f->small_scope =
		(float)obs_data_get_double(settings, "small_scope") / 100.0f;
	f->box_y = (float)obs_data_get_double(settings, "box_y") / 200.0f;
	f->box_h = (float)obs_data_get_double(settings, "box_h") / 100.0f;
	f->box_w = (float)obs_data_get_double(settings, "box_w") / 100.0f;
	if (f->box_h < 0.3f)
		f->box_h = 0.3f;
	if (f->box_w < 0.3f)
		f->box_w = 0.3f;
	if (f->small_scope < 0.2f)
		f->small_scope = 0.2f;

	f->big_eyes = (float)obs_data_get_double(settings, "big_eyes") / 100.0f;
	f->nose_slim = (float)obs_data_get_double(settings, "nose_slim") / 100.0f;
	f->mouth_slim =
		(float)obs_data_get_double(settings, "mouth_slim") / 100.0f;
	f->lip_thin = (float)obs_data_get_double(settings, "lip_thin") / 100.0f;

	/* 预设直接覆盖分段参数；只有「自定义」才用滑杆 */
	switch (f->preset) {
	case 0: /* 自然窄脸：只轻收两颊，V 形很淡 */
		f->cheek = 0.55f;
		f->jaw = 0.55f;
		f->chin = 0.40f;
		f->forehead = 0.35f;
		f->small_face = 0.30f;
		f->fh_pos = -0.62f;
		f->cheek_pos = 0.02f;
		f->jaw_pos = 0.58f;
		f->chin_pos = 0.86f;
		break;
	case 1: /* 精致 V：颧骨少动，重点收下颌 */
		f->cheek = 0.35f;
		f->jaw = 0.90f;
		f->chin = 0.80f;
		f->forehead = 0.30f;
		f->small_face = 0.25f;
		f->fh_pos = -0.62f;
		f->cheek_pos = 0.02f;
		f->jaw_pos = 0.58f;
		f->chin_pos = 0.86f;
		break;
	case 2: /* 强力 V：整体收窄 + 下颌上提 */
		f->cheek = 0.60f;
		f->jaw = 1.35f;
		f->chin = 1.10f;
		f->forehead = 0.55f;
		f->small_face = 0.55f;
		f->fh_pos = -0.62f;
		f->cheek_pos = 0.02f;
		f->jaw_pos = 0.58f;
		f->chin_pos = 0.86f;
		break;
	case 3: /* 小翘下巴：下颌收一点，下巴提得多 */
		f->cheek = 0.25f;
		f->jaw = 0.60f;
		f->chin = 1.40f;
		f->forehead = 0.20f;
		f->small_face = 0.20f;
		f->fh_pos = -0.62f;
		f->cheek_pos = 0.02f;
		f->jaw_pos = 0.58f;
		f->chin_pos = 0.92f;
		break;
	case 4: /* 小脸（整脸等比收窄，不动下巴线条） */
		f->cheek = 0.0f;
		f->jaw = 0.0f;
		f->chin = 0.0f;
		f->forehead = 0.0f;
		f->small_face = 1.00f;
		f->fh_pos = -0.62f;
		f->cheek_pos = 0.02f;
		f->jaw_pos = 0.58f;
		f->chin_pos = 0.86f;
		break;
	case 5: /* 额头窄脸：收额头与颧骨，下颌轻收 */
		f->cheek = 0.55f;
		f->jaw = 0.45f;
		f->chin = 0.35f;
		f->forehead = 1.10f;
		f->small_face = 0.15f;
		f->fh_pos = -0.70f;
		f->cheek_pos = -0.10f;
		f->jaw_pos = 0.58f;
		f->chin_pos = 0.86f;
		break;
	default: /* 自定义，沿用滑杆 */
		break;
	}
}

static void beauty_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_double(settings, "slim", 40.0);
	obs_data_set_default_double(settings, "smooth", 55.0);
	obs_data_set_default_double(settings, "white", 15.0);
	obs_data_set_default_double(settings, "rosy", 10.0);
	obs_data_set_default_int(settings, "interval", 5);
	obs_data_set_default_double(settings, "follow", 60.0);
	obs_data_set_default_bool(settings, "show_box", false);
	obs_data_set_default_int(settings, "preset", 1);
	obs_data_set_default_double(settings, "cheek", 50.0);
	obs_data_set_default_double(settings, "jaw", 90.0);
	obs_data_set_default_double(settings, "chin", 80.0);
	obs_data_set_default_double(settings, "forehead", 30.0);
	obs_data_set_default_double(settings, "small_face", 25.0);
	obs_data_set_default_double(settings, "fh_pos", 19.0);
	obs_data_set_default_double(settings, "cheek_pos", 51.0);
	obs_data_set_default_double(settings, "jaw_pos", 79.0);
	obs_data_set_default_double(settings, "chin_pos", 93.0);
	obs_data_set_default_double(settings, "inner", 25.0);
	obs_data_set_default_double(settings, "small_scope", 100.0);
	obs_data_set_default_double(settings, "box_y", 0.0);
	obs_data_set_default_double(settings, "box_h", 100.0);
	obs_data_set_default_double(settings, "box_w", 100.0);
	obs_data_set_default_double(settings, "big_eyes", 25.0);
	obs_data_set_default_double(settings, "nose_slim", 15.0);
	obs_data_set_default_double(settings, "mouth_slim", 10.0);
	obs_data_set_default_double(settings, "lip_thin", 0.0);
}

static obs_properties_t *beauty_get_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *p = obs_properties_create();

	obs_properties_add_float_slider(p, "slim",
					u8"瘦脸总强度", 0.0,
					100.0, 1.0);

	obs_property_t *preset = obs_properties_add_list(
		p, "preset", u8"窄脸模式", OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(preset, u8"自然窄脸（轻收两颊）", 0);
	obs_property_list_add_int(preset, u8"精致 V（重点收下颌）", 1);
	obs_property_list_add_int(preset, u8"强力 V（整脸收窄）", 2);
	obs_property_list_add_int(preset, u8"小翘下巴（提下巴）", 3);
	obs_property_list_add_int(preset, u8"小脸（整脸收窄）", 4);
	obs_property_list_add_int(preset, u8"额头窄脸", 5);
	obs_property_list_add_int(preset, u8"自定义", 6);

	obs_properties_add_float_slider(p, "cheek",
					u8"颧骨收窄（自定义用）", 0.0,
					150.0, 1.0);
	obs_properties_add_float_slider(p, "jaw",
					u8"下颌收窄（自定义用）", 0.0,
					150.0, 1.0);
	obs_properties_add_float_slider(p, "chin",
					u8"下巴上提（自定义用）", 0.0,
					150.0, 1.0);
	obs_properties_add_float_slider(p, "forehead",
					u8"额头收窄（自定义用）", 0.0,
					150.0, 1.0);
	obs_properties_add_float_slider(p, "small_face",
					u8"整脸收窄・小脸（自定义用）", 0.0,
					150.0, 1.0);

	obs_properties_add_text(p, "hint_pos",
				u8"— 作用位置：0=发际线，50=脸中（眼鼻之间），100=下巴 —",
				OBS_TEXT_INFO);
	obs_properties_add_float_slider(p, "fh_pos",
					u8"额头位置（自定义用）", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "cheek_pos",
					u8"颧骨位置（自定义用）", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "jaw_pos",
					u8"下颌位置（自定义用）", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "chin_pos",
					u8"下巴位置（自定义用）", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "inner",
					u8"内侧保护・鼻子不动区宽度（自定义用）", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "small_scope",
					u8"小脸作用范围（自定义用）", 40.0,
					200.0, 1.0);

	obs_properties_add_text(p, "hint_box",
				u8"— 人脸框微调：位置不对时先调这里，再调上面的分区 —",
				OBS_TEXT_INFO);
	obs_properties_add_float_slider(p, "box_y",
					u8"检测框上/下偏移", -50.0,
					50.0, 1.0);
	obs_properties_add_float_slider(p, "box_h",
					u8"检测框高度缩放", 50.0,
					200.0, 1.0);
	obs_properties_add_float_slider(p, "box_w",
					u8"检测框宽度缩放", 50.0,
					200.0, 1.0);

	obs_properties_add_text(p, "hint_face",
				u8"— 五官微调（需要能检测到人脸，靠眼/鼻/嘴关键点定位）—",
				OBS_TEXT_INFO);
	obs_properties_add_float_slider(p, "big_eyes",
					u8"大眼睛", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "nose_slim",
					u8"鼻翼收窄", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "mouth_slim",
					u8"嘴宽收窄", 0.0,
					100.0, 1.0);
	obs_properties_add_float_slider(p, "lip_thin",
					u8"唇厚变薄", 0.0,
					100.0, 1.0);

	obs_properties_add_float_slider(p, "smooth",
					u8"磨皮",
					0.0, 200.0, 1.0);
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
				u8"窄脸靠自动检测人脸：「窄脸模式」选风格 → 用「瘦脸总强度」调幅度；选「自定义」时下面所有滑杆生效（各分区强度、位置、内侧保护、小脸范围、检测框微调）。检测不到人脸时只做磨皮/美白。",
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
	float lm[10] = {0};
	bool got = detect_face(f, data, linesize, DET_W, DET_H, &ncx, &ncy,
			       &nw, &nh, lm);
	gs_stagesurface_unmap(f->stage);


	int64_t now = os_gettime_ns();

	if (got) {
		/* 检测结果只作为「目标值」，真正的缓动在每帧更新 */
		if (!f->have_face) {
			f->cx = ncx;
			f->cy = ncy;
			f->fw = nw;
			f->fh = nh;
			f->tcx = ncx;
			f->tcy = ncy;
			f->tfw = nw;
			f->tfh = nh;
			f->face_w = 0.0f;
			f->have_face = true;

			for (int i = 0; i < 5; i++) {
				float ox = nw > 1e-5f
						   ? (lm[i * 2 + 0] - ncx) / nw
						   : 0.0f;
				float oy = nh > 1e-5f
						   ? (lm[i * 2 + 1] - ncy) / nh
						   : 0.0f;
				f->lm_off[i * 2 + 0] = f->lm_toff[i * 2 + 0] = ox;
				f->lm_off[i * 2 + 1] = f->lm_toff[i * 2 + 1] = oy;
			}
			f->have_lm = true;
		} else {
			float a = f->follow;
			f->tcx += (ncx - f->tcx) * a;
			f->tcy += (ncy - f->tcy) * a;
			f->tfw += (nw - f->tfw) * a;
			f->tfh += (nh - f->tfh) * a;

			/* 关键点用更慢的跟随，压住逐帧抖动 */
			float al = a * 0.30f;
			for (int i = 0; i < 5; i++) {
				float ox = nw > 1e-5f
						   ? (lm[i * 2 + 0] - ncx) / nw
						   : 0.0f;
				float oy = nh > 1e-5f
						   ? (lm[i * 2 + 1] - ncy) / nh
						   : 0.0f;
				f->lm_toff[i * 2 + 0] +=
					(ox - f->lm_toff[i * 2 + 0]) * al;
				f->lm_toff[i * 2 + 1] +=
					(oy - f->lm_toff[i * 2 + 1]) * al;
			}
			f->have_lm = true;
		}
		f->target_w = 1.0f;
		f->last_face_ns = now;
		if (f->log_budget > 0) {
			f->log_budget--;
			blog(LOG_INFO,
			     "[face-beauty] 检测到人脸 box=(%.3f,%.3f) 尺寸=(%.3f,%.3f)",
			     ncx, ncy, nw, nh);
		}
	} else {
		/* 超过 0.6 秒没检测到就淡出瘦脸（不是硬关掉） */
		if (f->have_face && (now - f->last_face_ns) > 600000000LL)
			f->target_w = 0.0f;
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

	/* 逐帧缓动：框和权重都朝目标值平滑靠拢，避免跳变 */
	{
		int64_t now = os_gettime_ns();
		float dt = f->last_anim_ns ? (float)(now - f->last_anim_ns) / 1e9f
					   : 0.016f;
		f->last_anim_ns = now;
		if (dt > 0.2f)
			dt = 0.2f;
		/* 时间常数越大越跟手越快；这里按「每秒 20 次」的收敛速度 */
		float kf = 1.0f - expf(-dt / 0.09f);
		float kw = 1.0f - expf(-dt / 0.18f);
		f->cx += (f->tcx - f->cx) * kf;
		f->cy += (f->tcy - f->cy) * kf;
		f->fw += (f->tfw - f->fw) * kf;
		f->fh += (f->tfh - f->fh) * kf;
		f->face_w += (f->target_w - f->face_w) * kw;
		if (f->face_w < 0.002f && f->target_w < 0.01f)
			f->face_w = 0.0f;

		/* 五官偏移：慢跟随 + 死区，只有明显移动才跟，压住抖动 */
		float kl = 1.0f - expf(-dt / 0.30f);
		for (int i = 0; i < 10; i++) {
			float t = f->lm_toff[i];
			float c = f->lm_off[i];
			float dz = (i & 1) ? 0.030f : 0.022f;
			float d = t - c;
			float m = d < 0.0f ? -d : d;
			float g = m > dz ? (m - dz) / m : 0.0f;
			f->lm_off[i] = c + d * g * kl;
		}
	}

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

	/* 五官区域：偏移量 × 脸宽/高 + 脸心 = 实际位置；半径按脸宽换算，
	   纵向乘宽高比纠正成圆形 */
	const float aspect = (float)bw / (float)bh;
	const float fwid = f->fw * 0.5f;
	struct vec4 eye_l, eye_r, nose, mouth;
	float elas = f->have_lm ? f->face_w : 0.0f;

	float e1x = f->cx + f->lm_off[0] * f->fw;
	float e1y = f->cy + f->lm_off[1] * f->fh;
	float e2x = f->cx + f->lm_off[2] * f->fw;
	float e2y = f->cy + f->lm_off[3] * f->fh;
	float nsx = f->cx + f->lm_off[4] * f->fw;
	float nsy = f->cy + f->lm_off[5] * f->fh;
	float m1x = f->cx + f->lm_off[6] * f->fw;
	float m1y = f->cy + f->lm_off[7] * f->fh;
	float m2x = f->cx + f->lm_off[8] * f->fw;
	float m2y = f->cy + f->lm_off[9] * f->fh;

	float erx = fwid * 0.50f, ery = fwid * 0.50f * aspect;
	float nrx = fwid * 0.50f, nry = fwid * 0.62f * aspect;
	float mrx2 = fwid * 0.80f, mry2 = fwid * 0.70f * aspect;

	vec4_set(&eye_l, e1x, e1y, erx, ery);
	vec4_set(&eye_r, e2x, e2y, erx, ery);
	vec4_set(&nose, nsx, nsy, nrx, nry);
	vec4_set(&mouth, (m1x + m2x) * 0.5f, (m1y + m2y) * 0.5f,
		 mrx2, mry2);

	gs_effect_set_texture(f->p_disp, f->disp_tex);
	gs_effect_set_float(f->p_slim, f->slim);
	gs_effect_set_float(f->p_maxshift, MAX_SHIFT);
	gs_effect_set_float(f->p_smooth, f->smooth_amt);
	gs_effect_set_float(f->p_white, f->white_amt);
	gs_effect_set_float(f->p_rosy, f->rosy_amt);
	gs_effect_set_float(f->p_showbox, f->showbox ? 1.0f : 0.0f);
	gs_effect_set_vec2(f->p_texel, &texel);
	gs_effect_set_vec4(f->p_facebox, &face);

	gs_effect_set_vec4(f->p_eyeL, &eye_l);
	gs_effect_set_vec4(f->p_eyeR, &eye_r);
	gs_effect_set_vec4(f->p_nose, &nose);
	gs_effect_set_vec4(f->p_mouth, &mouth);
	gs_effect_set_float(f->p_eyeamt, f->big_eyes * elas);
	gs_effect_set_float(f->p_noseamt, f->nose_slim * elas);
	gs_effect_set_float(f->p_mouthamt, f->mouth_slim * elas);
	gs_effect_set_float(f->p_lipamt, f->lip_thin * elas);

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
