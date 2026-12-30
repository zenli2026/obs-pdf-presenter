/*
 * obs-web-remote —— OBS 网页远程控制插件
 *
 * 在插件内起一个局域网 HTTP 服务，手机/平板/别的电脑打开浏览器即可：
 *   · 切换场景（输出）
 *   · 打开/关闭场景里每个源的显示
 *   · 可选查看场景实时缩略图
 *
 * 设计要点：
 *   · 没有任何第三方依赖（自写 Winsock HTTP 服务 + 内嵌单页）
 *   · HTTP 线程不直接碰 OBS，所有 obs_* 调用都经 obs_queue_task 转 UI/GRAPHICS 线程
 *   · 抓图复用粗粒度下采样 + stage surface 读回，输出 BMP（浏览器原生支持）
 *
 * 本项目按 GNU GPL v2 协议开源。
 */
#include <obs-module.h>
#include <obs.h>
#include <obs-hotkey.h>
#include <obs-frontend-api.h>
#include <graphics/graphics.h>
#include <graphics/vec4.h>
#include <graphics/matrix4.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#pragma comment(lib, "winhttp.lib")

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>

#define PLUGIN_NAME "obs-web-remote"
#define PLUGIN_VERSION "1.0.31"

#define DEFAULT_PORT 8899
#define THUMB_W 320
#define THUMB_H 180

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "zh-CN")

/* ============================ 线程桥接 ============================ */

struct task_ctx {
	std::function<void()> fn;
	bool done = false;
};

static void exec_task(void *param)
{
	task_ctx *c = (task_ctx *)param;
	if (c && c->fn)
		c->fn();
	if (c)
		c->done = true;
}

/* 把一段逻辑丢到 UI 线程并等待完成（HTTP 线程调用） */
static void run_ui(std::function<void()> fn)
{
	task_ctx c;
	c.fn = std::move(fn);
	obs_queue_task(OBS_TASK_UI, exec_task, &c, true);
}

/* graphics 线程上的任务必须在进入图形上下文后才能调用 gs_* 接口 */
static void exec_task_graphics(void *param)
{
	obs_enter_graphics();
	exec_task(param);
	obs_leave_graphics();
}

/* 把一段逻辑丢到 graphics 线程并等待完成 */
static void run_graphics(std::function<void()> fn)
{
	task_ctx c;
	c.fn = std::move(fn);
	obs_queue_task(OBS_TASK_GRAPHICS, exec_task_graphics, &c, true);
}

/* ============================ 小工具 ============================ */

static std::string json_escape(const std::string &in)
{
	std::string out;
	out.reserve(in.size() + 8);
	for (unsigned char c : in) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (c < 0x20) {
				char b[8];
				snprintf(b, sizeof(b), "\\u%04x", c);
				out += b;
			} else {
				out += (char)c;
			}
		}
	}
	return out;
}

static int hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static std::string url_decode(const std::string &in)
{
	std::string out;
	out.reserve(in.size());
	for (size_t i = 0; i < in.size(); i++) {
		if (in[i] == '+') {
			out += ' ';
		} else if (in[i] == '%' && i + 2 < in.size()) {
			int h = hex_val(in[i + 1]);
			int l = hex_val(in[i + 2]);
			if (h >= 0 && l >= 0) {
				out += (char)((h << 4) | l);
				i += 2;
			} else {
				out += in[i];
			}
		} else {
			out += in[i];
		}
	}
	return out;
}

/* ============================ 场景/源查询 ============================ */

struct src_entry {
	std::string name;
	bool visible = true;
	int depth = 0;
};

struct scene_entry {
	std::string name;
	bool current = false;
	std::vector<src_entry> sources;
};

static bool enum_items_cb(obs_scene_t *scene, obs_sceneitem_t *item,
			  void *param)
{
	UNUSED_PARAMETER(scene);
	std::vector<src_entry> *out = (std::vector<src_entry> *)param;
	obs_source_t *src = obs_sceneitem_get_source(item);
	if (!src)
		return true;
	src_entry e;
	e.name = obs_source_get_name(src);
	e.visible = obs_sceneitem_visible(item);
	e.depth = 0;
	out->push_back(e);

	/* 群组往下钻一层，方便控制组内元素 */
	obs_scene_t *inner = obs_scene_from_source(src);
	if (inner) {
		std::vector<src_entry> kids;
		obs_scene_enum_items(inner, enum_items_cb, &kids);
		for (auto &k : kids) {
			k.depth = 1;
			k.name = "└ " + k.name;
			out->push_back(k);
		}
	}
	return true;
}

static std::vector<scene_entry> collect_scenes(std::string &current)
{
	std::vector<scene_entry> scenes;
	run_ui([&]() {
		obs_source_t *cur = obs_frontend_get_current_scene();
		if (cur) {
			current = obs_source_get_name(cur);
			obs_source_release(cur);
		}
		obs_frontend_source_list list = {};
		obs_frontend_get_scenes(&list);
		for (size_t i = 0; i < list.sources.num; i++) {
			obs_source_t *sc = list.sources.array[i];
			scene_entry e;
			e.name = obs_source_get_name(sc);
			e.current = (e.name == current);
			obs_scene_t *os = obs_scene_from_source(sc);
			if (os)
				obs_scene_enum_items(os, enum_items_cb,
						     &e.sources);
			scenes.push_back(e);
		}
		obs_frontend_source_list_free(&list);
	});
	return scenes;
}

static bool switch_scene(const std::string &name)
{
	bool ok = false;
	run_ui([&]() {
		obs_source_t *sc = obs_get_source_by_name(name.c_str());
		if (!sc)
			return;
		obs_source_t *cur = obs_frontend_get_current_scene();
		if (cur && cur == sc) {
			obs_source_release(cur);
			obs_source_release(sc);
			ok = true;
			return;
		}
		obs_frontend_set_current_scene(sc);
		obs_source_release(sc);
		ok = true;
	});
	return ok;
}

/* 在场景（含一层群组）里找同名源并设置可见性 */
struct vis_ctx {
	const std::string *name;
	bool visible;
	bool found;
};

static bool vis_enum_cb(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	UNUSED_PARAMETER(scene);
	vis_ctx *c = (vis_ctx *)param;
	obs_source_t *src = obs_sceneitem_get_source(item);
	obs_scene_t *inner = src ? obs_scene_from_source(src) : nullptr;
	if (inner) {
		obs_sceneitem_t *it =
			obs_scene_find_source(inner, c->name->c_str());
		if (it) {
			obs_sceneitem_set_visible(it, c->visible);
			c->found = true;
			return false;
		}
	}
	return true;
}

static bool set_visible_in_scene(obs_scene_t *scene, const std::string &name,
				 bool visible)
{
	obs_sceneitem_t *item = obs_scene_find_source(scene, name.c_str());
	if (item) {
		obs_sceneitem_set_visible(item, visible);
		return true;
	}
	vis_ctx ctx = {&name, visible, false};
	obs_scene_enum_items(scene, vis_enum_cb, &ctx);
	return ctx.found;
}

static bool set_source_visible(const std::string &scene,
			       const std::string &source, bool visible)
{
	bool ok = false;
	run_ui([&]() {
		obs_source_t *sc = obs_get_source_by_name(scene.c_str());
		if (!sc)
			return;
		obs_scene_t *os = obs_scene_from_source(sc);
		if (os)
			ok = set_visible_in_scene(os, source, visible);
		obs_source_release(sc);
	});
	return ok;
}

/* ============================ 缩略图抓取 ============================ */

struct thumb_req {
	std::string scene;
	std::vector<unsigned char> rgba;
	bool ok = false;
};

static void capture_thumb_task(void *param)
{
	thumb_req *r = (thumb_req *)param;
	obs_source_t *sc = obs_get_source_by_name(r->scene.c_str());
	if (!sc) {
		blog(LOG_WARNING, "[web-remote] 缩略图：找不到源 %s",
		     r->scene.c_str());
		return;
	}

	uint32_t sw = obs_source_get_width(sc);
	uint32_t sh = obs_source_get_height(sc);
	if (sw == 0 || sh == 0) {
		sw = 1920;
		sh = 1080;
	}

	obs_view_t *view = obs_view_create();
	obs_view_set_source(view, 0, sc);

	gs_texrender_t *tr = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	gs_texture_t *full = nullptr;
	if (tr && gs_texrender_begin(tr, sw, sh)) {
		/* texrender_begin 只切渲染目标，不设投影矩阵；不设 ortho 场景会画到画布外 */
		struct vec4 clear_color;
		vec4_zero(&clear_color);
		clear_color.w = 1.0f;
		gs_clear(GS_CLEAR_COLOR, &clear_color, 0, 0);
		gs_ortho(0.0f, (float)sw, 0.0f, (float)sh, -100.0f, 100.0f);
		obs_view_render(view);
		gs_texrender_end(tr);
		full = gs_texrender_get_texture(tr);
	} else {
		blog(LOG_WARNING, "[web-remote] 缩略图：渲染目标创建失败 %ux%u",
		     sw, sh);
	}

	gs_texture_t *thumb = nullptr;
	gs_stagesurf_t *stage = nullptr;
	if (full) {
		thumb = gs_texture_create(THUMB_W, THUMB_H, GS_RGBA, 1,
					  nullptr, GS_RENDER_TARGET);
	}
	if (thumb) {
		gs_set_render_target(thumb, nullptr);
		gs_viewport_push();
		gs_set_viewport(0, 0, THUMB_W, THUMB_H);
		gs_ortho(0.0f, (float)THUMB_W, 0.0f, (float)THUMB_H, -100.0f,
			 100.0f);
		gs_effect_t *eff = obs_get_base_effect(OBS_EFFECT_DEFAULT);
		gs_technique_t *tech = gs_effect_get_technique(eff, "Draw");
		gs_effect_set_texture(gs_effect_get_param_by_name(eff, "image"),
				      full);
		gs_technique_begin(tech);
		gs_technique_begin_pass(tech, 0);
		gs_draw_sprite(full, 0, THUMB_W, THUMB_H);
		gs_technique_end_pass(tech);
		gs_technique_end(tech);
		gs_viewport_pop();
		gs_set_render_target(nullptr, nullptr);
		gs_flush();

		stage = gs_stagesurface_create(THUMB_W, THUMB_H, GS_RGBA);
		if (stage) {
			gs_stage_texture(stage, thumb);
			unsigned char *ptr = nullptr;
			uint32_t linesize = 0;
			if (gs_stagesurface_map(stage, &ptr, &linesize)) {
				r->rgba.resize((size_t)THUMB_W * THUMB_H * 4);
				for (int y = 0; y < THUMB_H; y++) {
					memcpy(&r->rgba[(size_t)y * THUMB_W * 4],
					       ptr + (size_t)y * linesize,
					       (size_t)THUMB_W * 4);
				}
				gs_stagesurface_unmap(stage);
				r->ok = true;
			} else {
				blog(LOG_WARNING,
				     "[web-remote] 缩略图：读回像素失败");
			}
		} else {
			blog(LOG_WARNING, "[web-remote] 缩略图：暂存表面创建失败");
		}
	}

	if (stage)
		gs_stagesurface_destroy(stage);
	if (thumb)
		gs_texture_destroy(thumb);
	if (tr)
		gs_texrender_destroy(tr);
	obs_view_destroy(view);
	obs_source_release(sc);
}

static void put16(std::vector<unsigned char> &b, unsigned v)
{
	b.push_back((unsigned char)(v & 0xFF));
	b.push_back((unsigned char)((v >> 8) & 0xFF));
}

static void put32(std::vector<unsigned char> &b, unsigned v)
{
	b.push_back((unsigned char)(v & 0xFF));
	b.push_back((unsigned char)((v >> 8) & 0xFF));
	b.push_back((unsigned char)((v >> 16) & 0xFF));
	b.push_back((unsigned char)((v >> 24) & 0xFF));
}

/* RGBA（自上而下）→ 24 位 BMP（自下而上） */
static std::vector<unsigned char> rgba_to_bmp(const std::vector<unsigned char> &rgba,
					      int w, int h)
{
	const int rowRaw = w * 3;
	const int padding = (4 - (rowRaw % 4)) % 4;
	const int rowSize = rowRaw + padding;
	const unsigned dataSize = (unsigned)(rowSize * h);

	std::vector<unsigned char> bmp;
	bmp.reserve(54 + dataSize + 8);

	bmp.push_back('B');
	bmp.push_back('M');
	put32(bmp, 54 + dataSize);
	put16(bmp, 0);
	put16(bmp, 0);
	put32(bmp, 54);

	put32(bmp, 40);
	put32(bmp, (unsigned)w);
	put32(bmp, (unsigned)h);
	put16(bmp, 1);
	put16(bmp, 24);
	put32(bmp, 0);
	put32(bmp, dataSize);
	put32(bmp, 2835);
	put32(bmp, 2835);
	put32(bmp, 0);
	put32(bmp, 0);

	for (int y = h - 1; y >= 0; y--) {
		const unsigned char *row = &rgba[(size_t)y * w * 4];
		for (int x = 0; x < w; x++) {
			bmp.push_back(row[x * 4 + 2]); /* B */
			bmp.push_back(row[x * 4 + 1]); /* G */
			bmp.push_back(row[x * 4 + 0]); /* R */
		}
		for (int p = 0; p < padding; p++)
			bmp.push_back(0);
	}
	return bmp;
}

/* ============================ 按键注入 ============================ */

struct hk_scan {
	int n_left = 0;
	int n_right = 0;
	int n_page_up = 0;
	int n_page_down = 0;
	std::vector<obs_hotkey_id> prev_ids;
	std::vector<obs_hotkey_id> next_ids;
};

static bool hk_bind_cb(void *data, size_t idx, obs_hotkey_binding_t *b)
{
	UNUSED_PARAMETER(idx);
	hk_scan *s = (hk_scan *)data;
	obs_key_combination_t c = obs_hotkey_binding_get_key_combination(b);
	if (c.key == OBS_KEY_LEFT)
		s->n_left++;
	else if (c.key == OBS_KEY_RIGHT)
		s->n_right++;
	else if (c.key == OBS_KEY_PAGEUP)
		s->n_page_up++;
	else if (c.key == OBS_KEY_PAGEDOWN)
		s->n_page_down++;
	return true;
}

static bool hk_scan_cb(void *data, obs_hotkey_id id, obs_hotkey_t *hk)
{
	hk_scan *s = (hk_scan *)data;
	const char *nm = obs_hotkey_get_name(hk);
	if (nm) {
		std::string n = nm;
		if (n.find(".next") != std::string::npos)
			s->next_ids.push_back(id);
		else if (n.find(".prev") != std::string::npos)
			s->prev_ids.push_back(id);
	}
	return true;
}

/* dir: 0=左 1=右。
 * 优先按真实按键注入（等同键盘 ←/→，若绑的是 PageUp/PageDown 也照发），
 * 否则回退到把所有 prev/next 类热键都触发一遍——具体哪个源响应，
 * 由插件自己按「是否在当前场景」判断。 */
static std::string send_arrow_action(int dir)
{
	std::string how = "none";
	run_ui([&]() {
		hk_scan sc;
		obs_enum_hotkeys(hk_scan_cb, &sc);
		obs_enum_hotkey_bindings(hk_bind_cb, &sc);
		bool use_arrow = dir ? (sc.n_right > 0 || sc.n_page_down > 0)
				     : (sc.n_left > 0 || sc.n_page_up > 0);
		if (use_arrow) {
			obs_key_combination_t c;
			memset(&c, 0, sizeof(c));
			if (dir)
				c.key = sc.n_right > 0 ? OBS_KEY_RIGHT
						       : OBS_KEY_PAGEDOWN;
			else
				c.key = sc.n_left > 0 ? OBS_KEY_LEFT
						      : OBS_KEY_PAGEUP;
			obs_hotkey_inject_event(c, true);
			obs_hotkey_inject_event(c, false);
			how = "arrow";
			return;
		}
		const std::vector<obs_hotkey_id> &ids =
			dir ? sc.next_ids : sc.prev_ids;
		if (ids.empty())
			return;
		for (obs_hotkey_id id : ids) {
			obs_hotkey_trigger_routed_callback(id, true);
			obs_hotkey_trigger_routed_callback(id, false);
		}
		how = "hotkey";
	});
	return how;
}

/* 内置演示源复位：触发名字里带 restart/replay/reset/first 的热键
 * （比如 obs-pdf-presenter 的「重新播放」就是回到第一页） */
static bool hk_reset_cb(void *data, obs_hotkey_id id, obs_hotkey_t *hk)
{
	std::vector<obs_hotkey_id> *v = (std::vector<obs_hotkey_id> *)data;
	const char *nm = obs_hotkey_get_name(hk);
	if (!nm)
		return true;
	std::string n = nm;
	if (n.find(".restart") != std::string::npos ||
	    n.find(".replay") != std::string::npos ||
	    n.find(".reset") != std::string::npos ||
	    n.find(".first") != std::string::npos)
		v->push_back(id);
	return true;
}

static std::string send_internal_reset()
{
	std::string how = "none";
	run_ui([&]() {
		std::vector<obs_hotkey_id> ids;
		obs_enum_hotkeys(hk_reset_cb, &ids);
		if (ids.empty())
			return;
		for (obs_hotkey_id id : ids) {
			obs_hotkey_trigger_routed_callback(id, true);
			obs_hotkey_trigger_routed_callback(id, false);
		}
		how = "hotkey";
	});
	return how;
}

/* ============================ HTTP 服务 ============================ */

static std::string build_state_json()
{
	std::string current;
	std::vector<scene_entry> scenes = collect_scenes(current);

	std::string out;
	out.reserve(2048);
	out += "{\"current\":\"";
	out += json_escape(current);
	out += "\",\"scenes\":[";
	for (size_t i = 0; i < scenes.size(); i++) {
		if (i)
			out += ",";
		out += "{\"name\":\"";
		out += json_escape(scenes[i].name);
		out += "\",\"current\":";
		out += scenes[i].current ? "true" : "false";
		out += ",\"sources\":[";
		for (size_t j = 0; j < scenes[i].sources.size(); j++) {
			if (j)
				out += ",";
			out += "{\"name\":\"";
			out += json_escape(scenes[i].sources[j].name);
			out += "\",\"visible\":";
			out += scenes[i].sources[j].visible ? "true" : "false";
			out += "}";
		}
		out += "]}";
	}
	out += "]}";
	return out;
}

static const char *PAGE_HTML =
	"<!doctype html><html lang=\"zh-CN\"><head>"
	"<meta charset=\"utf-8\">"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,"
	"maximum-scale=1,user-scalable=no,viewport-fit=cover\">"
	"<title>OBS 远程控制</title><style>"
	"*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}"
	"body{margin:0;background:#16181c;color:#e8eaed;font:15px/1.4 "
	"\"Microsoft YaHei UI\",\"PingFang SC\",system-ui,sans-serif;"
	"padding:12px 12px 96px;user-select:none}"
	"header{display:flex;flex-wrap:nowrap;align-items:center;gap:7px;"
	"margin-bottom:14px}"
	"#cur{flex:1 1 auto;min-width:0;font-size:13px;color:#9aa0a6;"
	"white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
	"#cur b{color:#ff6b6b;font-size:15px}"
	"#tgl,#tgl2{flex:none;display:flex;align-items:center;gap:4px;"
	"font-size:12px;white-space:nowrap;color:#9aa0a6;background:#212429;"
	"border-radius:20px;padding:5px 9px}"
	"#tgl input,#tgl2 input{margin:0;width:14px;height:14px}"
	"#rt{flex:none;font-size:12px;white-space:nowrap;color:#ffb4b4;"
	"background:#2b2528;border:0;border-radius:20px;padding:7px 10px;"
	"font-family:inherit}"
	"#rt:disabled{color:#6a7078;background:#1f2227}"
	"[hidden]{display:none!important}"
	".tabs{display:flex;gap:8px;margin:0 0 12px}"
	".tab{flex:1;padding:9px 0;border:0;border-radius:10px;background:#212429;"
	"color:#9aa0a6;font:inherit;font-size:14px;font-weight:600}"
	".tab.on{background:#2b2528;color:#ffb4b4}"
	"#flowBar{display:flex;align-items:center;gap:10px;margin-bottom:10px}"
	"#flowTitle{flex:1;font-size:12px;color:#8b9096}"
	"#flowEdit,#flowAdd,#flowSave,#flowCancel,#flowExport,#flowImport{border:0;"
	"border-radius:20px;padding:8px 12px;font:inherit;font-size:13px;"
	"background:#212429;color:#e8eaed}"
	"#flowRows .grip{flex:none;width:24px;height:34px;display:flex;"
	"align-items:center;justify-content:center;color:#6f757d;font-size:15px;"
	"touch-action:none;cursor:grab;user-select:none}"
	"#flowRows .frow.drag{opacity:.55}"
	"#flowRows .frow.drag .grip{color:#ffb4b4}"
	".seg .bd img{width:100%;max-width:200px;border-radius:6px;margin-bottom:6px;"
	"display:block;background:#000;aspect-ratio:16/9;object-fit:cover}"
	"#flowSave{background:#2e9e5b;color:#fff}"
	"#musBar{position:sticky;top:0;z-index:36;display:flex;align-items:center;"
	"gap:8px;background:#2b2528;border:1px solid #3d3539;"
	"color:#ffb4b4;border-radius:10px;padding:9px 12px;margin-bottom:10px;"
	"font-size:13px;box-shadow:0 4px 14px rgba(0,0,0,.45)}"
	"#musBar .t{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;"
	"white-space:nowrap}"
	"#musStop{border:0;border-radius:16px;padding:6px 12px;font:inherit;"
	"font-size:12px;background:#3a3f46;color:#e8eaed;flex:none}"
	".seg .mu{display:inline-block;font-size:11px;color:#8fd18f;"
	"margin-left:6px;font-weight:400;max-width:100%;overflow:hidden;"
	"text-overflow:ellipsis;white-space:nowrap;vertical-align:bottom}"
	"#flowRows .frow{flex-wrap:wrap}"
	"#flowRows .mline{flex:1 0 100%;display:flex;align-items:center;gap:6px;"
	"padding-left:30px;margin-top:-2px;font-size:12px;color:#8b9096;"
	"min-width:0}"
	"#flowRows .mline .mn{flex:1;min-width:0;overflow:hidden;"
	"text-overflow:ellipsis;white-space:nowrap;color:#8fd18f}"
	"#flowRows .mline button{border:0;border-radius:14px;padding:5px 10px;"
	"font:inherit;font-size:11px;background:#262a30;color:#9aa0a6;flex:none}"
	"#flowRows .mline button.on{background:#2b2528;color:#8fd18f}"
	"#musToolbar{display:flex;align-items:center;gap:8px;margin-bottom:12px;"
	"flex-wrap:wrap}"
	"#musTitle{flex:1;min-width:0;font-size:12px;color:#8b9096;"
	"white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
	"#musList .mtag{flex:none;font-size:11px;padding:2px 7px;border-radius:10px;"
	"background:#2b3a2b;color:#8fd18f}"
	"#musList .mtag.bad{background:#3a2b2b;color:#e08b8b}"
	"#musToolbar button{border:0;border-radius:20px;padding:8px 12px;"
	"font:inherit;font-size:12px;background:#212429;color:#e8eaed;flex:none}"
	"#musToolbar button.on{background:#2d4536;color:#a8f0bd}"
	"#musList .mrow{display:flex;align-items:center;gap:8px;flex-wrap:wrap;"
	"background:#212429;border-radius:12px;padding:12px;margin-bottom:10px}"
	"#musList .mrow .mn{flex:1 1 auto;min-width:0;overflow:hidden;"
	"text-overflow:ellipsis;white-space:nowrap;font-size:15px}"
	"#musList .mrow .msz{font-size:11px;color:#6f757d;flex:none}"
	"#musList .mrow button{border:0;border-radius:18px;padding:12px 16px;"
	"font:inherit;font-size:14px;font-weight:600;background:#262a30;"
	"color:#9aa0a6;flex:none;min-width:78px}"
	"#musList .mrow button.pl{background:#2b2528;color:#8fd18f}"
	"#musList .mrow .mvol{flex:1 0 100%;display:flex;align-items:center;"
	"gap:8px;font-size:12px;color:#8b9096;margin-top:2px}"
	"#musList .mrow .mvol input[type=range]{flex:1;min-width:0;height:30px;"
	"accent-color:#8fd18f}"
	"#musList .mrow .mvol b{flex:none;font-size:12px;color:#8fd18f;"
	"min-width:40px;text-align:right}"
	/* 方块视图：PC 自动多列，手机一行三个 */
	"#musList.mgrid{display:grid;gap:10px;"
	"grid-template-columns:repeat(auto-fill,minmax(230px,1fr))}"
	"#musList .gitem{background:#212429;border-radius:12px;padding:10px;"
	"display:flex;flex-direction:column;gap:6px;min-width:0}"
	"#musList .gitem .mn{font-size:14px;overflow:hidden;text-overflow:ellipsis;"
	"white-space:nowrap}"
	"#musList .gitem .mtag{align-self:flex-start;font-size:11px;padding:2px 7px;"
	"border-radius:10px;background:#2b3a2b;color:#8fd18f}"
	"#musList .gitem .mtag.bad{background:#3a2b2b;color:#e08b8b}"
	"#musList .gitem button{border:0;border-radius:14px;padding:10px 8px;"
	"font:inherit;font-size:13px;font-weight:600;background:#262a30;"
	"color:#8fd18f;min-height:40px}"
	"#musList .gitem button.pl.on{background:#2d4536;color:#a8f0bd}"
	"#musList .gitem .mvol{display:flex;align-items:center;gap:4px;"
	"font-size:11px;color:#8b9096}"
	"#musList .gitem .mvol input{flex:1;min-width:0;height:26px;"
	"accent-color:#8fd18f}"
	"#musList .gitem .mvol b{flex:none;font-size:11px;color:#8fd18f}"
	"@media(max-width:640px){#musList.mgrid{grid-template-columns:"
	"repeat(3,minmax(0,1fr));gap:6px}"
	"#musList .gitem{padding:7px;gap:4px}"
	"#musList .gitem .mn{font-size:12px}"
	"#musList .gitem button{padding:8px 4px;font-size:11px;min-height:34px}"
	"#musList .gitem .mvol{font-size:10px}}"
	".seg .mlist{display:flex;flex-wrap:wrap;gap:8px;margin-top:8px}"
	".seg .mpill{border:0;border-radius:16px;padding:12px 16px;font:inherit;"
	"font-size:14px;font-weight:600;background:#262a30;color:#8fd18f;"
	"min-height:44px;display:inline-flex;align-items:center;max-width:100%;"
	"overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
	".seg .mpill:active{transform:scale(.97);background:#33383f}"
	".seg .mpill.playing{background:#2d4536;color:#a8f0bd;"
	"box-shadow:0 0 0 1px #3f6a4a inset}"
	".seg .mpill.off{background:#1c1f24;color:#8b9096;font-weight:400;"
	"border:1px dashed #33383f}"
	".seg .mpill.off.playing{color:#a8f0bd;border-color:#3f6a4a;"
	"background:#243128}"
	"#flowRows .mchip{display:flex;align-items:center;gap:4px;"
	"background:#262a30;border-radius:16px;padding:6px 6px 6px 12px;"
	"font-size:13px;color:#8fd18f;max-width:100%;min-width:0;min-height:34px}"
	"#flowRows .mchip span{overflow:hidden;text-overflow:ellipsis;"
	"white-space:nowrap;min-width:0}"
	"#flowRows .mchip button{border:0;background:transparent;color:#9aa0a6;"
	"font:inherit;font-size:17px;padding:0 7px;flex:none}"
	"#flowRows select.madd{flex:none;font-size:13px;padding:8px 10px;"
	"border-radius:16px;width:auto;max-width:170px;min-height:34px}"
	".seg{display:flex;gap:8px;align-items:stretch;margin-bottom:8px}"
	".seg .tm{flex:none;width:50px;text-align:right;font-size:12px;"
	"color:#8b9096;padding-top:14px;font-variant-numeric:tabular-nums}"
	".seg .ln{flex:none;width:2px;background:#2c3138;position:relative}"
	".seg .ln:before{content:'';position:absolute;left:-4px;top:12px;"
	"width:10px;height:10px;border-radius:50%;background:#3a3f46}"
	".seg.live .ln:before{background:#ff4d4d}"
	".seg .bd{flex:1;background:#212429;border-radius:10px;padding:9px 12px;"
	"border-left:3px solid transparent;transition:.12s}"
	".seg.live .bd{border-left-color:#ff4d4d;background:#2b2528}"
	".seg:active .bd{transform:scale(.99)}"
	".seg .nm{font-weight:600;font-size:15px;word-break:break-all}"
	".seg .sc{font-size:12px;color:#9aa0a6;margin-top:3px;word-break:break-all}"
	".seg .sc b{color:#ffb4b4;font-weight:600}"
	"#flowRows .frow{display:flex;gap:6px;margin-bottom:8px;align-items:center}"
	"#flowRows input,#flowRows select{background:#16181c;border:1px solid #2c3138;"
	"border-radius:8px;color:#e8eaed;font:inherit;font-size:13px;padding:8px;"
	"min-width:0}"
	"#flowRows input.t{width:64px;flex:none;text-align:center}"
	"#flowRows input.n{flex:1}"
	"#flowRows select{flex:1}"
	".del{flex:none;border:0;background:#2b2528;color:#ff8b8b;"
	"border-radius:8px;width:34px;height:34px;font-size:16px}"
	"#flowEditor{margin-top:10px;border-top:1px solid #262a30;padding-top:12px}"
	"#flowEditor .frow:last-child{margin-bottom:0}"
	"#grid{display:grid;gap:10px;grid-template-columns:repeat(2,1fr)}"
	"@media(min-width:720px){#grid{grid-template-columns:repeat(4,1fr)}}"
	"@media(min-width:1100px){#grid{grid-template-columns:repeat(6,1fr)}}"
	".card{position:relative;background:#212429;border-radius:12px;"
	"border-left:4px solid transparent;padding:10px;min-height:74px;"
	"display:flex;flex-direction:column;justify-content:center;"
	"transition:.12s;overflow:hidden}"
	".card:active{transform:scale(.97)}"
	".card.on{border-left-color:#ff4d4d;background:#2b2528}"
	".card .nm{font-weight:600;font-size:15px;word-break:break-all}"
	".card .tag{font-size:11px;color:#ff6b6b;margin-top:3px}"
	".card .gear{position:absolute;right:6px;bottom:4px;font-size:13px;"
	"color:#8b9096;padding:6px}"
	".card img{width:100%;border-radius:6px;margin-bottom:6px;display:block;"
	"background:#000}"
	"#sheet{position:fixed;left:0;right:0;bottom:0;max-height:76vh;"
	"overflow:auto;background:#1c1f24;border-radius:16px 16px 0 0;"
	"padding:14px 14px 24px;transform:translateY(105%);transition:.22s;"
	"box-shadow:0 -8px 30px rgba(0,0,0,.6)}"
	"#sheet.open{transform:translateY(0)}"
	"#sheet h3{margin:0 0 10px;font-size:15px;display:flex;"
	"align-items:center;justify-content:space-between}"
	"#sheet h3 span{color:#8b9096;font-weight:400;font-size:13px}"
	".row{display:flex;align-items:center;gap:10px;padding:11px 4px;"
	"border-bottom:1px solid #262a30}"
	".row .n{flex:1;font-size:14px;word-break:break-all}"
	".row .n.dim{color:#7d838a}"
	".sw{width:46px;height:26px;border-radius:14px;background:#3a3f46;"
	"position:relative;flex:none;transition:.15s}"
	".sw:after{content:'';position:absolute;top:3px;left:3px;width:20px;"
	"height:20px;border-radius:50%;background:#e8eaed;transition:.15s}"
	".sw.on{background:#2e9e5b}.sw.on:after{left:23px}"
	".empty{color:#7d838a;font-size:13px;padding:8px 2px}"
	"#pkWrap{position:fixed;inset:0;background:rgba(0,0,0,.55);z-index:60;"
	"display:flex;align-items:center;justify-content:center;padding:14px}"
	"#pkWrap[hidden]{display:none}"
	"#pkBox{background:#1c1f24;border-radius:14px;width:min(760px,100%);"
	"max-height:82vh;display:flex;flex-direction:column;padding:14px;"
	"box-shadow:0 12px 40px rgba(0,0,0,.6)}"
	"#pkBox .pkTop{display:flex;align-items:center;justify-content:space-between;"
	"font-size:15px;margin-bottom:10px}"
	"#pkBox .pkTop span{color:#8b9096;font-size:13px;cursor:pointer}"
	"#pkBox .pkRow{display:flex;gap:8px;align-items:center;margin-bottom:10px}"
	"#pkBox input{flex:1;min-width:0;background:#12151a;border:1px solid #2a2f36;"
	"color:#e8eaed;border-radius:10px;padding:11px 10px;font:inherit;"
	"font-size:13px}"
	"#pkBox button{border:0;border-radius:18px;padding:11px 14px;font:inherit;"
	"font-size:13px;background:#2b3038;color:#e8eaed;flex:none}"
	"#pkList{flex:1;overflow:auto;min-height:120px;border-top:1px solid #262a30}"
	"#pkList .pit{display:flex;align-items:center;gap:10px;padding:12px 4px;"
	"border-bottom:1px solid #262a30;font-size:14px;cursor:pointer}"
	"#pkList .pit .nm{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;"
	"white-space:nowrap}"
	"#pkList .pit .sz{color:#6f757d;font-size:11px;flex:none}"
	"#pkList .pit.dir .nm{color:#8fb8e0}"
	"#impWrap{position:fixed;inset:0;background:rgba(0,0,0,.55);z-index:60;"
	"display:flex;align-items:center;justify-content:center;padding:16px}"
	"#impWrap[hidden]{display:none}"
	"#impBox{background:#1c1f24;border-radius:14px;padding:16px;"
	"width:min(430px,100%);display:flex;flex-direction:column;gap:10px;"
	"box-shadow:0 12px 40px rgba(0,0,0,.6)}"
	"#impBox b{font-size:15px;margin-bottom:2px}"
	"#impBox button{border:0;border-radius:12px;padding:15px 14px;font:inherit;"
	"font-size:14px;background:#2b3038;color:#e8eaed;text-align:left}"
	"#impBox #impCancel{background:transparent;color:#8b9096;text-align:center;"
	"padding:8px}"
	"#keybar{position:fixed;left:0;right:0;bottom:0;z-index:30;display:flex;"
	"gap:10px;padding:10px 12px 12px;background:#121418;"
	"border-top:1px solid #262a30}"
	"#keybar button{flex:1;height:50px;border:0;border-radius:12px;"
	"background:#212429;color:#e8eaed;font:inherit;font-size:17px;"
	"font-weight:600;transition:.1s}"
	"#keybar button:active,#keybar button.hit{background:#3a3f46;"
	"transform:scale(.97)}"
	"#keybar .lbl{font-size:11px;color:#6f757d;display:block;"
	"font-weight:400;margin-top:1px}"
	"#pptView{padding:4px 0 6px}"
	"#pptState{text-align:center;font-size:15px;color:#9aa0a6;margin:2px 0 16px}"
	"#pptState b{color:#ffb4b4;font-size:30px;font-variant-numeric:tabular-nums}"
	"#pptPad{display:flex;gap:14px}"
	"#pptPad button{flex:1;min-height:170px;border:0;border-radius:18px;"
	"background:#212429;color:#e8eaed;font:inherit;font-size:26px;"
	"font-weight:700;display:flex;flex-direction:column;align-items:center;"
	"justify-content:center;gap:8px;transition:.1s}"
	"#pptPad button:active,#pptPad button.hit{background:#3a3f46;"
	"transform:scale(.98)}"
	"#pptPad .ar{font-size:46px;line-height:1;font-weight:400}"
	"#pptPad button:disabled{opacity:.5}"
	"#pptReset{display:block;margin:14px auto 0;border:0;border-radius:24px;"
	"padding:14px 26px;font:inherit;font-size:15px;font-weight:600;"
	"background:#212429;color:#9aa0a6;min-height:52px}"
	"#pptReset:active{background:#3a3f46}"
	"#pptHint{text-align:center;font-size:12px;color:#6f757d;margin-top:16px;"
	"line-height:1.8}"
	"#pptTop{display:none}"
	"#pptBack{position:fixed;right:14px;bottom:88px;z-index:40;border:0;"
	"border-radius:24px;padding:12px 18px;font:inherit;font-size:14px;"
	"font-weight:600;background:#212429;color:#e8eaed;"
	"box-shadow:0 6px 22px rgba(0,0,0,.5)}"
	"#pptBack:active{background:#3a3f46}"
	"#fabPpt{position:fixed;right:14px;bottom:88px;z-index:40;border:0;"
	"border-radius:26px;padding:12px 18px;background:#212429;color:#9aa0a6;"
	"font:inherit;font-size:13px;font-weight:600;"
	"box-shadow:0 6px 22px rgba(0,0,0,.55)}"
	"#fabPpt.on{background:#2b2528;color:#ffb4b4}"
	"#fabPpt:active{transform:scale(.96)}"
	"</style></head><body>"
	"<header><div id=\"cur\">当前输出：<b>--</b></div>"
	"<label id=\"tgl\"><input type=\"checkbox\" id=\"thumb\">缩略图</label>"
	"<label id=\"tgl2\"><input type=\"checkbox\" id=\"pptExt\">外部PPT</label>"
	"<button id=\"rt\" disabled>刷新</button>"
	"</header>"
	"<div class=\"tabs\"><button class=\"tab on\" data-tab=\"scenes\">场景</button>"
	"<button class=\"tab\" data-tab=\"flow\">流程</button>"
	"<button class=\"tab\" data-tab=\"music\">音乐</button>"
	"<button class=\"tab\" data-tab=\"ppt\">PPT 摇控</button></div>"
	"<div id=\"musBar\" hidden><span>♪</span><span class=\"t\"></span>"
	"<button id=\"musStop\">停止</button></div>"
	"<div id=\"scenesView\"><div id=\"grid\"></div></div>"
	"<div id=\"musicView\" hidden>"
	"<div id=\"musToolbar\"><span id=\"musTitle\">音乐库</span>"
	"<button id=\"musUp\">＋ 上传</button>"
	"<button id=\"musAddLocal\">＋ 本机文件</button>"
	"<button id=\"musAddUrl\">＋ 链接</button>"
	"<button id=\"musView\">方块</button>"
	"<button id=\"musEdit\">编辑</button>"
	"<button id=\"musExp\">导出清单</button>"
	"<button id=\"musPack\">导出文件包</button>"
	"<button id=\"musImp\">导入</button></div>"
	"<div id=\"musList\"></div></div>"
	"<div id=\"flowView\" hidden>"
	"<div id=\"flowBar\"><span id=\"flowTitle\"></span>"
	"<button id=\"flowEdit\">编辑</button></div>"
	"<div id=\"flowList\"></div>"
	"<div id=\"flowEditor\" hidden><div id=\"flowRows\"></div>"
	"<div class=\"frow\"><button id=\"flowAdd\">＋ 添加环节</button>"
	"<button id=\"flowSave\">保存</button>"
	"<button id=\"flowCancel\">取消</button></div>"
	"<div class=\"frow\"><button id=\"flowExport\">导出 JSON</button>"
	"<button id=\"flowImport\">导入 JSON</button>"
	"<input type=\"file\" id=\"flowFile\" accept=\".json,application/json\" hidden>"
	"</div></div></div>"
	"<div id=\"pptView\" hidden>"
	"<div id=\"pptTop\"><button id=\"pptBack\">← 返回</button></div>"
	"<div id=\"pptState\">PPT 状态读取中…</div>"
	"<div id=\"pptPad\">"
	"<button id=\"pptPrev\"><span class=\"ar\">◀</span>上一页</button>"
	"<button id=\"pptNext\"><span class=\"ar\">▶</span>下一页</button></div>"
	"<button id=\"pptReset\">⟲ 复位到第一页</button>"
	"<div id=\"pptHint\">电脑上用 PowerPoint 打开文稿并按 F5 进入放映，"
	"这里就能直接遥控翻页<br>不抢窗口焦点，OBS 画面切走也照样能用</div>"
	"</div>"
	"<button id=\"fabPpt\" hidden>外部PPT：关</button>"
	"<audio id=\"pa\" preload=\"auto\"></audio>"
	"<input type=\"file\" id=\"musFile\" accept=\"audio/*\" hidden>"
	"<input type=\"file\" id=\"memFile\" accept=\"audio/*\" multiple hidden>"
	"<input type=\"file\" id=\"musImpFile\" accept=\".json,.zip\""
	" hidden>"
	"<div id=\"impWrap\" hidden><div id=\"impBox\">"
	"<b>导入</b>"
	"<button id=\"impFileBtn\">选 JSON 清单 / 文件包 .zip</button>"
	"<button id=\"impUrlBtn\">粘贴一条音频链接</button>"
	"<button id=\"impCancel\">取消</button></div></div>"
	"<div id=\"pkWrap\" hidden><div id=\"pkBox\">"
	"<div class=\"pkTop\"><b>添加本地音乐</b><span id=\"pkClose\">关闭</span></div>"
	"<div class=\"pkRow\"><button id=\"pkUp\">↑ 上级</button>"
	"<input id=\"pkDir\" placeholder=\"文件夹路径，或直接粘一条完整文件路径\">"
	"<button id=\"pkGo\">打开</button></div>"
	"<div id=\"pkList\"></div>"
	"<div class=\"pkRow\"><input id=\"pkUrl\" placeholder=\"音频直链 https://...\">"
	"<button id=\"pkUrlAdd\">添加链接</button></div>"
	"</div></div>"
	"<div id=\"sheet\"><h3><b id=\"sheetTitle\">场景</b>"
	"<span id=\"sheetClose\">关闭</span></h3><div id=\"rows\"></div></div>"
	"<div id=\"keybar\"><button id=\"kL\">◀ 左<span class=\"lbl\">上一页</span>"
	"</button><button id=\"kR\">右 ▶<span class=\"lbl\">下一页</span>"
	"</button></div><script>"
	"var state=null,openScene=null,showThumb=false,lastSig='',lastThumb=null;"
	"var optimisticUntil=0;"
	"var isPC=!/Android|iPhone|iPad|iPod|Mobile|HarmonyOS|Windows Phone/i"
	".test(navigator.userAgent);var isPhone=!isPC;var musTarget=-1;"
	"function api(p){return fetch(p,{cache:'no-store'}).then(function(r){"
	"if(!r.ok)throw 0;return r;})}"
	"function esc(s){return s.replace(/[&<>\\\"]/g,function(c){return"
	"({'&':'&amp;','<':'&lt;','>':'&gt;','\\\"':'&quot;'})[c]})}"
	"function namesSig(){var a=[];state.scenes.forEach(function(s){"
	"a.push(s.name)});return a.join('\\u0001')}"
	"function thumbSrc(n){return '/api/thumb?scene='+encodeURIComponent(n)"
	"+'&t='+Date.now()}"
	"function buildGrid(){"
	"var g=document.getElementById('grid');var h='';"
	"state.scenes.forEach(function(s,i){"
	"h+='<div class=\"card'+(s.current?' on':'')+'\" data-i=\"'+i+'\">';"
	"if(showThumb)h+='<img data-th=\"'+i+'\" src=\"'+thumbSrc(s.name)"
	"+'\" loading=\"lazy\">';"
	"h+='<div class=\"nm\">'+esc(s.name)+'</div>';"
	"if(s.current)h+='<div class=\"tag\">● 输出中</div>';"
	"h+='<div class=\"gear\" data-gear=\"'+i+'\">≡</div></div>';"
	"});"
	"g.innerHTML=h;"
	"lastSig=namesSig();lastThumb=showThumb;"
	"document.getElementById('rt').disabled=!showThumb;"
	"}"
	"function updateStates(){"
	"var cards=document.querySelectorAll('#grid .card');"
	"if(cards.length!==state.scenes.length){buildGrid();return;}"
	"for(var i=0;i<state.scenes.length;i++){"
	"var s=state.scenes[i],c=cards[i];if(!c)continue;"
	"if(s.current)c.classList.add('on');else c.classList.remove('on');"
	"var tag=c.querySelector('.tag');"
	"if(s.current&&!tag){var d=document.createElement('div');"
	"d.className='tag';d.textContent='● 输出中';c.appendChild(d);}"
	"if(!s.current&&tag)tag.parentNode.removeChild(tag);"
	"}}"
	"function render(){"
	"if(!state)return;"
	"document.querySelector('#cur b').textContent=state.current||'--';"
	"if(namesSig()!==lastSig||showThumb!==lastThumb)buildGrid();"
	"else updateStates();"
	"}"
	"function refreshThumbs(){"
	"if(!showThumb||!state)return;"
	"var bt=document.getElementById('rt');var jobs=[];"
	"Array.prototype.forEach.call(document.querySelectorAll('#grid img[data-th]'),"
	"function(im){var s=state.scenes[+im.getAttribute('data-th')];"
	"if(s)jobs.push([im,s.name])});"
	"Array.prototype.forEach.call(document.querySelectorAll('#flowList img[data-ft]'),"
	"function(im){var it=(flow.items||[])[+im.getAttribute('data-ft')];"
	"if(it&&it.s)jobs.push([im,it.s])});"
	"if(!jobs.length){bt.disabled=false;return;}"
	"bt.disabled=true;var left=jobs.length;"
	"jobs.forEach(function(p){var n=new Image();"
	"n.onload=function(){p[0].src=n.src;if(--left===0)bt.disabled=false};"
	"n.onerror=function(){if(--left===0)bt.disabled=false};"
	"n.src=thumbSrc(p[1]);});"
	"}"
	"document.getElementById('grid').addEventListener('click',function(e){"
	"var gear=e.target.closest('[data-gear]');"
	"if(gear){openSources(+gear.getAttribute('data-gear'));return;}"
	"var card=e.target.closest('.card');if(!card)return;"
	"var s=state.scenes[+card.getAttribute('data-i')];"
	/* 手机上先本地变色，不等服务器回话，慢网络也不会有"点了没反应" */
	"state.scenes.forEach(function(x){x.current=(x.name===s.name)});"
	"state.current=s.name;render();"
	"optimisticUntil=Date.now()+2500;"
	"api('/api/scene?name='+encodeURIComponent(s.name))"
	".then(function(){optimisticUntil=0;})"
	".catch(function(){optimisticUntil=0;tick();});});"
	"function openSources(i){"
	"var s=state.scenes[i];openScene=i;"
	"document.getElementById('sheetTitle').textContent=s.name;"
	"var rows=document.getElementById('rows');"
	"if(!s.sources.length){rows.innerHTML='<div class=\"empty\">该场景下没有可控制的源</div>';}"
	"else{var h='';s.sources.forEach(function(src,j){"
	"h+='<div class=\"row\"><div class=\"n'+(src.visible?'':' dim')+'\">'"
	"+esc(src.name)+'</div><div class=\"sw'+(src.visible?' on':'')+'\" "
	"data-j=\"'+j+'\"></div></div>';});rows.innerHTML=h;}"
	"document.getElementById('sheet').classList.add('open');"
	"}"
	"document.getElementById('rows').addEventListener('click',function(e){"
	"var sw=e.target.closest('.sw');if(!sw)return;"
	"var s=state.scenes[openScene];var src=s.sources[+sw.getAttribute('data-j')];"
	"var v=!src.visible;"
	"api('/api/visible?scene='+encodeURIComponent(s.name)+'&source='+"
	"encodeURIComponent(src.name)+'&visible='+(v?1:0)).then(function(){"
	"src.visible=v;openSources(openScene);});});"
	"document.getElementById('sheetClose').onclick=function(){"
	"document.getElementById('sheet').classList.remove('open');};"
	"document.getElementById('thumb').onchange=function(e){"
	"showThumb=e.target.checked;lastFlowSig='';render();"
	"if(!document.getElementById('flowView').hidden)renderFlow();};"
	"if(/[?&]thumb=1/.test(location.search)){"
	"showThumb=true;document.getElementById('thumb').checked=true;"
	"document.getElementById('rt').disabled=false;}"
	"document.getElementById('rt').onclick=refreshThumbs;"
	"function keyPress(key,btn){"
	"if(btn){btn.classList.add('hit');"
	"setTimeout(function(){btn.classList.remove('hit')},140);}"
	"api('/api/key?k='+key).catch(function(){"
	"if(btn)btn.classList.remove('hit');});}"
	"document.getElementById('kL').onclick=function(){"
	"pptGo('prev',this);};"
	"document.getElementById('kR').onclick=function(){"
	"pptGo('next',this);};"
	"var flow={items:[]},flowEditing=false,flowDraft=[],lastFlowSig='';"
	"var flowOpen=-1;"
	"var flowActive=-1;"
	"try{flowActive=parseInt(localStorage.getItem('obsFlowActive')||'-1',10);"
	"if(isNaN(flowActive))flowActive=-1;"
	"}catch(e){flowActive=-1}"
	"function saveActive(){try{localStorage.setItem('obsFlowActive',"
	"String(flowActive))}catch(e){}}"
	"function liveIdx(items){"
	"if(flowActive>=0&&items[flowActive]&&state&&"
	"items[flowActive].s===state.current)return flowActive;"
	"for(var i=0;i<items.length;i++){"
	"if(items[i].s&&state&&state.current===items[i].s)return i;}"
	"return -1;}"
	"function flowSig(){var a=[];(flow.items||[]).forEach(function(x){"
	"a.push((x.t||'')+'|'+(x.n||'')+'|'+(x.s||''))});"
	"a.push(showThumb?'T1':'T0');return a.join('\\u0002')}"
	"function updateFlowLive(){"
	"var items=flow.items||[];var li=liveIdx(items);"
	"Array.prototype.forEach.call(document.querySelectorAll('#flowList .seg'),"
	"function(sg){var idx=+sg.getAttribute('data-seg');var it=items[idx];"
	"if(!it)return;var live=(idx===li&&!!it.s);"
	"if(live)sg.classList.add('live');else sg.classList.remove('live');"
	"var sc=sg.querySelector('.sc');"
	"if(sc&&it.s)sc.innerHTML='场景：<b>'+esc(it.s)+'</b>'"
	"+(live?' ● 输出中':'');"
	"});"
	"}"
	"function loadFlow(){return api('/api/flow').then(function(r){"
	"return r.json()}).then(function(j){"
	"flow=(j&&j.items)?j:{items:[]};renderFlow();}).catch(function(){"
	"flow={items:[]};renderFlow();})}"
	"function sceneNames(){var a=[];if(state)state.scenes.forEach(function(s){"
	"a.push(s.name)});return a}"
	"function renderFlow(){"
	"var list=document.getElementById('flowList');var items=flow.items||[];"
	"document.getElementById('flowTitle').textContent='共 '+items.length+' 个环节';"
	"var sg=flowSig();"
	"if(sg===lastFlowSig&&!list.querySelector('.empty')){updateFlowLive();return;}"
	"lastFlowSig=sg;"
	"if(!items.length){list.innerHTML='<div class=\"empty\">还没有流程，"
	"点右上「编辑」先把环节填进来</div>';return;}"
	"var h='';var li=liveIdx(items);"
	"items.forEach(function(it,i){"
	"var sc=it.s||'';var live=(i===li&&!!sc);"
	"h+='<div class=\"seg'+(live?' live':'')+'\" data-seg=\"'+i+'\">';"
	"h+='<div class=\"tm\">'+(it.t?esc(it.t):'--:--')+'</div>';"
	"h+='<div class=\"ln\"></div><div class=\"bd\">';"
	"if(showThumb&&sc)h+='<img data-ft=\"'+i+'\" src=\"'+thumbSrc(sc)"
	"+'\" loading=\"lazy\">';"
	"h+='<div class=\"nm\">'+esc(it.n||('环节 '+(i+1)))+'</div>';"
	"h+=sc?('<div class=\"sc\">场景：<b>'+esc(sc)+'</b>'"
	"+(live?' ● 输出中':'')+'</div>'):'<div class=\"sc\">未关联场景</div>';"
	"var ms=itemMusic(it);"
	"if(ms.length){h+='<div class=\"mlist\">';"
	"var anyPlay=false;ms.forEach(function(mn){if(mn===musCur)anyPlay=true;});"
	/* 只有点开这个环节才出可点的音乐按钮，避免手滑直接播出去 */
	"if(i===flowOpen){"
	"ms.forEach(function(mn,k){h+='<button class=\"mpill'"
	"+(mn===musCur?' playing':'')+'\" data-mplay=\"'+i+':'"
	"+k+'\" title=\"点一下在电脑上播放\">'+(mn===musCur?'♪ 停止 ':'▶ ')"
	"+esc(mn)+'</button>'});"
	"}else{h+='<button class=\"mpill off'+(anyPlay?' playing':'')+'\" "
	"data-mopen=\"'+i+'\">♪ '+esc(ms[anyPlay?ms.indexOf(musCur):0])"
	"+(ms.length>1?' 等 '+ms.length+' 首':'')"
	"+(anyPlay?' · 播放中':'')+'</button>';}"
	"h+='</div>';}"
	"h+='</div></div>';"
	"});"
	"var ly0=list.getBoundingClientRect().top;"
	"list.innerHTML=h;"
	"var ly1=list.getBoundingClientRect().top;"
	"if(ly1!==ly0)window.scrollBy(0,ly1-ly0);"
	"}"
	"document.getElementById('flowList').addEventListener('click',function(e){"
	"var mo=e.target.closest('[data-mopen]');"
	"if(mo){flowOpen=+mo.getAttribute('data-mopen');"
	"lastFlowSig='';renderFlow();return;}"
	"var mp=e.target.closest('[data-mplay]');"
	"if(mp){var pk=mp.getAttribute('data-mplay').split(':');"
	"var mIt=(flow.items||[])[+pk[0]];if(!mIt)return;"
	"var nm=itemMusic(mIt)[+pk[1]];if(!nm)return;"
	"if(musCur===nm)stopMusic();else playMusic(nm);return;}"
	"var seg=e.target.closest('[data-seg]');if(!seg||flowEditing)return;"
	"var idx=+seg.getAttribute('data-seg');"
	"var it=(flow.items||[])[idx];if(!it)return;"
	"if(!it.s){alert('这个环节还没关联场景');return;}"
	"flowActive=idx;saveActive();updateFlowLive();"
	"if(flowOpen!==idx){flowOpen=idx;lastFlowSig='';renderFlow();}"
	/* 同样先本地点亮，再发指令；不重画流程，页面不跳 */
	"if(state){state.scenes.forEach(function(x){x.current=(x.name===it.s)});"
	"state.current=it.s;}"
	"optimisticUntil=Date.now()+2500;"
	"api('/api/scene?name='+encodeURIComponent(it.s))"
	".then(function(){optimisticUntil=0;})"
	".catch(function(){optimisticUntil=0;tick();});});"
	"function renderEditor(){"
	"var box=document.getElementById('flowRows');var names=sceneNames();var h='';"
	"flowDraft.forEach(function(it,i){"
	"h+='<div class=\"frow\" data-row=\"'+i+'\">';"
	"h+='<div class=\"grip\" data-grip=\"'+i+'\">≡</div>';"
	"h+='<input class=\"t\" data-i=\"'+i+'\" data-f=\"t\" value=\"'+esc(it.t||'')"
	"+'\" placeholder=\"14:05\">';"
	"h+='<input class=\"n\" data-i=\"'+i+'\" data-f=\"n\" value=\"'+esc(it.n||'')"
	"+'\" placeholder=\"环节名称\">';"
	"h+='<select data-i=\"'+i+'\" data-f=\"s\"><option value=\"\">（不关联）</option>';"
	"names.forEach(function(nm){h+='<option value=\"'+esc(nm)+'\"'"
	"+(nm===it.s?' selected':'')+'>'+esc(nm)+'</option>'});"
	"h+='</select><button class=\"del\" data-del=\"'+i+'\">×</button>';"
	"if(!isPhone){"
	"var ms=itemMusic(it);"
	"h+='<div class=\"mline\">';"
	"ms.forEach(function(mn,k){h+='<span class=\"mchip\"><span>♪ '+esc(mn)"
	"+'</span><button data-mrm2=\"'+i+':'+k+'\">×</button></span>';});"
	"h+='<select class=\"madd\" data-madd=\"'+i+'\">"
	"<option value=\"\">＋ 加音乐</option>';"
	"musLib.forEach(function(m){"
	"if(ms.indexOf(m.name)<0)h+='<option value=\"'+esc(m.name)+'\">'"
	"+esc(m.name)+'</option>';});"
	"h+='</select></div>';}"
	"h+='</div>';"
	"});"
	"box.innerHTML=h;"
	"Array.prototype.forEach.call(box.children,function(r,i){"
	"r.__d=flowDraft[i];});"
	"}"
	"var dragRow=null;"
	"function renumberTimes(){"
	"var re=/^\\s*\\d{1,2}:\\d{2}\\s*$/;var ts=[];"
	"flowDraft.forEach(function(x){if(re.test(x.t||''))ts.push(x.t.trim())});"
	"if(!ts.length)return;ts.sort();var k=0;"
	"flowDraft.forEach(function(x){if(re.test(x.t||''))x.t=ts[k++]});"
	"}"
	"function syncDraft(e){"
	"var el=e.target;if(!el.getAttribute)return;"
	"var i=+el.getAttribute('data-i');var f=el.getAttribute('data-f');"
	"if(!f||isNaN(i)||!flowDraft[i])return;flowDraft[i][f]=el.value;"
	"}"
	"document.getElementById('flowRows').addEventListener('input',syncDraft);"
	"document.getElementById('flowRows').addEventListener('change',syncDraft);"
	"document.getElementById('flowRows').addEventListener('click',function(e){"
	"var b=e.target.closest('[data-del]');"
	"if(b){flowDraft.splice(+b.getAttribute('data-del'),1);"
	"flowActive=-1;saveActive();renderEditor();return;}"
	"var mx=e.target.closest('[data-mrm2]');"
	"if(mx){var mk=mx.getAttribute('data-mrm2').split(':');"
	"var dit=flowDraft[+mk[0]];if(dit){itemMusic(dit).splice(+mk[1],1);}"
	"renderEditor();return;}});"
	"document.getElementById('flowRows').addEventListener('change',function(e){"
	"var sel=e.target.closest('[data-madd]');if(!sel||!sel.value)return;"
	"var di=+sel.getAttribute('data-madd');"
	"if(flowDraft[di]){itemMusic(flowDraft[di]).push(sel.value);}"
	"renderEditor();});"
	"document.getElementById('flowRows').addEventListener('pointerdown',function(e){"
	"var g=e.target.closest('[data-grip]');if(!g)return;"
	"var rows=document.getElementById('flowRows').children;"
	"dragRow=rows[+g.getAttribute('data-grip')];if(!dragRow)return;"
	"dragRow.classList.add('drag');"
	"if(e.cancelable)e.preventDefault();});"
	"window.addEventListener('pointermove',function(e){"
	"if(!dragRow)return;"
	"var box=document.getElementById('flowRows');"
	"var rows=Array.prototype.slice.call(box.children);"
	"var others=rows.filter(function(r){return r!==dragRow});"
	"var pos=others.length;"
	"for(var k=0;k<others.length;k++){"
	"var rc=others[k].getBoundingClientRect();"
	"if(e.clientY<rc.top+rc.height/2){pos=k;break}}"
	"var want=others.slice();want.splice(pos,0,dragRow);"
	"var ok=true;"
	"for(var k=0;k<want.length;k++){if(box.children[k]!==want[k]){ok=false;break}}"
	"if(!ok){want.forEach(function(r){box.appendChild(r)})}});"
	"window.addEventListener('pointerup',function(){"
	"if(!dragRow)return;"
	"dragRow.classList.remove('drag');"
	"var box=document.getElementById('flowRows');"
	"flowDraft=Array.prototype.slice.call(box.children).map(function(r){"
	"return r.__d}).filter(function(x){return !!x});"
	"dragRow=null;renumberTimes();flowActive=-1;saveActive();renderEditor();"
	"if(!document.getElementById('flowView').hidden)renderFlow();});"
	"function openEditor(){"
	"flowEditing=true;"
	"flowDraft=(flow.items||[]).map(function(x){"
	"return {t:x.t||'',n:x.n||'',s:x.s||'',m:itemMusic(x).slice()}});"
	"document.getElementById('flowEditor').hidden=false;"
	"document.getElementById('flowEdit').textContent='取消';renderEditor();}"
	"function closeEditor(){flowEditing=false;"
	"document.getElementById('flowEditor').hidden=true;"
	"document.getElementById('flowEdit').textContent='编辑';}"
	"document.getElementById('flowEdit').onclick=function(){"
	"if(flowEditing)closeEditor();else openEditor();};"
	"document.getElementById('flowCancel').onclick=closeEditor;"
	"document.getElementById('flowAdd').onclick=function(){"
	"flowDraft.push({t:'',n:'',s:(state?state.current:''),m:[]});renderEditor();};"
	"document.getElementById('flowSave').onclick=function(){"
	"var items=flowDraft.filter(function(x){"
	"return (x.n||'').trim()!==''||(x.s||'').trim()!==''});"
	"fetch('/api/flow',{method:'POST',"
	"headers:{'Content-Type':'text/plain;charset=UTF-8'},"
	"body:JSON.stringify({items:items})}).then(function(r){return r})"
	".then(function(){flow={items:items};closeEditor();"
	"flowActive=-1;saveActive();lastFlowSig='';renderFlow();})"
	".catch(function(){alert('保存失败，确认 OBS 还开着再试')});};"
	"document.getElementById('flowExport').onclick=function(){"
	"var data=JSON.stringify({items:flowDraft},null,2);"
	"var b=new Blob([data],{type:'application/json'});"
	"var u=URL.createObjectURL(b);var a=document.createElement('a');"
	"a.href=u;a.download='obs-flow.json';document.body.appendChild(a);"
	"a.click();"
	"setTimeout(function(){if(a.parentNode)a.parentNode.removeChild(a);"
	"URL.revokeObjectURL(u)},1500);};"
	"document.getElementById('flowImport').onclick=function(){"
	"document.getElementById('flowFile').click();};"
	"document.getElementById('flowFile').onchange=function(e){"
	"var f=e.target.files&&e.target.files[0];if(!f)return;"
	"var rd=new FileReader();"
	"rd.onload=function(){try{var j=JSON.parse(rd.result);"
	"var arr=(j&&j.items)?j.items:(Array.isArray(j)?j:null);"
	"if(!arr)throw 0;"
	"flowDraft=arr.map(function(x){return {t:(x&&x.t)||'',"
	"n:(x&&x.n)||'',s:(x&&x.s)||'',"
	"m:((x&&x.m)||((x&&x.a)?[x.a]:[])).slice()}});"
	"flowActive=-1;saveActive();"
	"renderEditor();}catch(err){alert('这个文件不是有效的流程 JSON')}};"
	"rd.readAsText(f);e.target.value='';};"
	"var pa=document.getElementById('pa');"
	"var musSeq=0,musVSeq=-1,musLib=[],musCur='';"
	"var musGrid=false,musEditMode=false;"
	"try{musGrid=localStorage.getItem('obsMusGrid')==='1'}catch(e){}";
	"function musEntry(n){for(var i=0;i<musLib.length;i++){"
	"if(musLib[i].name===n)return musLib[i];}return null;}"
	"var blobCur='';"
	"function musHint(t){var bar=document.getElementById('musBar');"
	"bar.hidden=false;bar.querySelector('.t').textContent=t;}"
	"var idbP=null;"
	"function idb(){if(idbP)return idbP;"
	"idbP=new Promise(function(res){try{var r=indexedDB.open('wrFiles',1);"
	"r.onupgradeneeded=function(){r.result.createObjectStore('h')};"
	"r.onsuccess=function(){res(r.result)};r.onerror=function(){res(null)};"
	"}catch(e){res(null)}});return idbP;}"
	"function putHandle(k,h){return idb().then(function(d){if(!d)return;"
	"var t=d.transaction('h','readwrite');t.objectStore('h').put(h,k);});}"
	"function getHandle(k){return idb().then(function(d){if(!d)return null;"
	"return new Promise(function(res){var t=d.transaction('h','readonly');"
	"var q=t.objectStore('h').get(k);"
	"q.onsuccess=function(){res(q.result||null)};"
	"q.onerror=function(){res(null)};});});}"
	"function permOk(h){if(!h.queryPermission)return Promise.resolve(true);"
	"return h.queryPermission({mode:'read'}).then(function(p){"
	"if(p==='granted')return true;"
	"if(!h.requestPermission)return false;"
	"return h.requestPermission({mode:'read'})"
	".then(function(q){return q==='granted'}).catch(function(){return false});"
	"}).catch(function(){return false});}"
	"function paFS(name){"
	"getHandle(name).then(function(o){if(!o)throw 0;"
	"if(!o.getFile)return o;"
	"return permOk(o).then(function(ok){if(!ok)throw 0;return o.getFile();});})"
	".then(function(f){if(blobCur)URL.revokeObjectURL(blobCur);"
	"blobCur=URL.createObjectURL(f);pa.src=blobCur;pa.currentTime=0;"
	"var p=pa.play();if(p&&p.catch)p.catch(function(){"
	"musHint('电脑浏览器拦住了声音：在电脑页面上点一下再试');});})"
	".catch(function(){musHint('先在电脑页面点一下，给「'+name+'」授权读取');});}"
	"function musSrc(n){var e=musEntry(n);"
	"if(e&&e.local)return '/api/music?action=localfile&n='+encodeURIComponent(n);"
	"return '/api/music?action=file&n='+encodeURIComponent(n)}"
	"function itemMusic(it){"
	"var m=it.m;if(!m){m=it.a?[it.a]:[];it.m=m;}return m;}"
	"function syncMusicPills(){"
	/* 只改流程里那几个音乐按钮的字和颜色，不重画整个流程列表，页面就不会跳 */
	"var items=(flow&&flow.items)||[];"
	"Array.prototype.forEach.call("
	"document.querySelectorAll('#flowList [data-mplay]'),function(b){"
	"var pk=(b.getAttribute('data-mplay')||'').split(':');"
	"var it=items[+pk[0]];if(!it)return;"
	"var nm=itemMusic(it)[+pk[1]];if(!nm)return;"
	"var on=(nm===musCur);"
	"if(on)b.classList.add('playing');else b.classList.remove('playing');"
	"b.textContent=(on?'♪ 停止 ':'▶ ')+nm;});"
	"Array.prototype.forEach.call("
	"document.querySelectorAll('#flowList [data-mopen]'),function(b){"
	"var it=items[+b.getAttribute('data-mopen')];if(!it)return;"
	"var ms=itemMusic(it);var on=false;"
	"for(var k=0;k<ms.length;k++){if(ms[k]===musCur)on=true;}"
	"if(on)b.classList.add('playing');else b.classList.remove('playing');});}"
	"function musShow(cmd,name){"
	"musCur=cmd==='play'?name:'';"
	"var bar=document.getElementById('musBar');"
	"var lst=document.getElementById('flowList');"
	"var r0=null;"
	/* 顶部播放条出现/消失会顶动页面，先量一下列表位置，稍后补偿滚动 */
	"if(lst&&!document.getElementById('flowView').hidden)"
	"r0=lst.getBoundingClientRect().top;"
	"if(cmd==='play'&&name){bar.hidden=false;"
	"bar.querySelector('.t').textContent='正在播放：'+name;}"
	"else{bar.hidden=true;}"
	"if(!document.getElementById('musicView').hidden)renderMusic();"
	"if(!document.getElementById('flowView').hidden)syncMusicPills();"
	"if(r0!=null&&lst){var r1=lst.getBoundingClientRect().top;"
	"if(r1!==r0)window.scrollBy(0,r1-r0);}}"
	"var actx=null,gain=null;"
	"function ensureGain(){"
	"try{if(!actx){var AC=window.AudioContext||window.webkitAudioContext;"
	"if(!AC)return false;"
	"actx=new AC();var src=actx.createMediaElementSource(pa);"
	"gain=actx.createGain();src.connect(gain);gain.connect(actx.destination);}"
	"if(actx.state==='suspended')actx.resume();"
	"return true;}catch(e){return false;}}"
	"function setVolPct(v){"
	"var g=Math.max(0,Math.min(200,v||100))/100;"
	"if(ensureGain()&&gain){gain.gain.value=g;try{pa.volume=1;}catch(e){}}"
	"else{try{pa.volume=Math.min(1,g);}catch(e){}}}"
	"function musApply(cmd,name,vol){"
	"musShow(cmd,name);"
	"if(!isPC)return;"
	"if(cmd==='play'&&name){"
	"setVolPct(vol);"
	"var me=musEntry(name);"
	"if(me&&me.fs){paFS(name);return;}"
	"var s=musSrc(name);"
	"if(pa.getAttribute('src')!==s){pa.src=s;}"
	"pa.currentTime=0;"
	"var p=pa.play();"
	"if(p&&p.catch)p.catch(function(){"
	"var bar=document.getElementById('musBar');bar.hidden=false;"
	"bar.querySelector('.t').textContent="
	"'电脑浏览器拦住了声音：在电脑页面上点一下再试';});"
	"}else{try{pa.pause();}catch(e){}pa.removeAttribute('src');}}"
	"function playMusic(nm){"
	"var v=100;"
	"for(var i=0;i<musLib.length;i++){if(musLib[i].name===nm)v=musLib[i].vol;}"
	/* 先本地生效（顶部条、按钮文字、电脑出声），不等网络回话 */
	"musApply('play',nm,v);"
	"fetch('/api/music?action=play&n='+encodeURIComponent(nm))"
	".then(function(r){return r.json()})"
	".then(function(j){if(j&&j.seq){musSeq=j.seq;musVSeq=j.vseq;"
	"if(j.vol!=null&&j.vol!==v){musApply('play',nm,j.vol);}}});}"
	"function stopMusic(){"
	"musApply('stop','');"
	"fetch('/api/music?action=stop').then(function(r){return r.json()})"
	".then(function(j){if(j&&j.seq){musSeq=j.seq;}});}"
	"function musSync(j){if(!j)return;"
	"if(j.seq!==musSeq){musSeq=j.seq;musVSeq=j.vseq;"
	"musApply(j.cmd,j.name,j.vol);return;}"
	"if(j.vseq!=null&&j.vseq!==musVSeq){musVSeq=j.vseq;"
	"if(isPC&&musCur)setVolPct(j.vol);}}"
	"document.getElementById('musStop').onclick=stopMusic;"
	"document.getElementById('musView').onclick=function(){"
	"musGrid=!musGrid;"
	"try{localStorage.setItem('obsMusGrid',musGrid?'1':'0')}catch(e){}"
	"renderMusic();};"
	"document.getElementById('musEdit').onclick=function(){"
	"musEditMode=!musEditMode;renderMusic();};"
	"document.getElementById('musAddUrl').onclick=function(){"
	"var u=prompt('音频直链（http / https，mp3 等）：','');if(!u)return;"
	"fetch('/api/music?action=addurl&p='+encodeURIComponent(u.trim()))"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('链接要 http:// 或 https:// 开头');"
	"return;}loadMusic();}).catch(function(){});};"
	"function fmtSize(b){if(!b)return '';return (b/1048576).toFixed(2)+' MB'}"
	"function renderMusic(){"
	"var box=document.getElementById('musList');if(!box)return;"
	"if(musGrid)box.classList.add('mgrid');else box.classList.remove('mgrid');"
	"var vbtn=document.getElementById('musView');"
	"if(vbtn)vbtn.textContent=musGrid?'列表':'方块';"
	"var ebtn=document.getElementById('musEdit');"
	"if(ebtn){ebtn.textContent=musEditMode?'完成':'编辑';"
	"ebtn.classList[musEditMode?'add':'remove']('on');}"
	"if(!musLib.length){box.innerHTML='<div class=\"empty\">音乐库还是空的'"
	"+(isPC?'，点上方「＋ 上传」加一首':'')+'</div>';return;}"
	"var h='';"
	"musLib.forEach(function(m,i){"
	"var on=(musCur===m.name);"
	"var vv=(m.vol==null?100:m.vol);"
	"var tag='';"
	"if(m.local){tag='<span class=\"mtag'+(m.ok===false?' bad':'')+'\">'"
	"+(m.url?'链接':(m.fs?'本机':(m.ok===false?'找不到':'本地')))+'</span>';}"
	"var editBtns=(isPC&&musEditMode)?"
	"('<button data-mren=\"'+i+'\">改名</button>'"
	"+'<button data-mrm=\"'+i+'\">'+(m.local?'移除':'删除')+'</button>'):'';"
	"if(musGrid){"
	"h+='<div class=\"gitem\"><div class=\"mn\">'+(on?'♪ ':'')+esc(m.name)"
	"+'</div>'+tag;"
	"h+='<button class=\"pl'+(on?' on':'')+'\" data-mplay2=\"'+i+'\">'"
	"+(on?'■ 停止':'▶ 播放')+'</button>';"
	"h+=editBtns;"
	"h+='<div class=\"mvol\"><input type=\"range\" min=\"0\" max=\"200\""
	" step=\"5\" value=\"'+vv+'\" data-mvol=\"'+i+'\"><b>'+vv+'%</b></div>';"
	"h+='</div>';"
	"}else{"
	"h+='<div class=\"mrow\"><div class=\"mn\">'+(on?'♪ ':'')+esc(m.name)"
	"+'</div>'+tag;"
	"h+='<div class=\"msz\">'+fmtSize(m.size)+'</div>';"
	"h+='<button class=\"pl\" data-mplay2=\"'+i+'\">'+(on?'停止':'▶ 播放')"
	"+'</button>';"
	"h+=editBtns;"
	"h+='<div class=\"mvol\">音量 <input type=\"range\" min=\"0\" max=\"200\""
	" step=\"5\" value=\"'+vv+'\" data-mvol=\"'+i+'\"><b>'+vv+'%</b></div>';"
	"h+='</div>';}"
	"});"
	"box.innerHTML=h;}"
	"function loadMusic(){return api('/api/music?action=list')"
	".then(function(r){return r.json()})"
	".then(function(j){musLib=(j&&j.items)?j.items:[];renderMusic();"
	"if(flowEditing)renderEditor();})"
	".catch(function(){musLib=[];renderMusic();})}"
	"function fixFlowMusic(oldName,newName){"
	"api('/api/flow').then(function(r){return r.json()}).then(function(j){"
	"var items=(j&&j.items)?j.items:[];var ch=false;"
	"items.forEach(function(x){var m=itemMusic(x);"
	"for(var i=0;i<m.length;i++){if(m[i]===oldName){m[i]=newName;ch=true;}}"
	"x.m=m;});"
	"if(!ch)return;"
	"return fetch('/api/flow',{method:'POST',"
	"headers:{'Content-Type':'text/plain;charset=UTF-8'},"
	"body:JSON.stringify({items:items})}).then(function(){loadFlow();});"
	"}).catch(function(){});}"
	"document.getElementById('musList').addEventListener('click',function(e){"
	"var p=e.target.closest('[data-mplay2]');"
	"if(p){var it=musLib[+p.getAttribute('data-mplay2')];if(!it)return;"
	"if(musCur===it.name)stopMusic();else playMusic(it.name);return;}"
	"var rn=e.target.closest('[data-mren]');"
	"if(rn){var m2=musLib[+rn.getAttribute('data-mren')];if(!m2)return;"
	"var nn=prompt('改名（要保留扩展名）：',m2.name);"
	"if(!nn||nn===m2.name)return;"
	"fetch('/api/music?action=rename&n='+encodeURIComponent(m2.name)"
	"+'&to='+encodeURIComponent(nn)).then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('改名失败');return;}"
	"fixFlowMusic(m2.name,nn);loadMusic();}).catch(function(){});return;}"
	"var rm=e.target.closest('[data-mrm]');"
	"if(rm){var m3=musLib[+rm.getAttribute('data-mrm')];if(!m3)return;"
	"if(!confirm((m3.local?'从库里移除「':'删除「')+m3.name+'」？'))return;"
	"fetch('/api/music?action=del&n='+encodeURIComponent(m3.name))"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('删除失败');return;}loadMusic();})"
	".catch(function(){});}});"
	"var volTimer=null;"
	"function postVol(mm){"
	"if(!mm)return;"
	"fetch('/api/music?action=vol&n='+encodeURIComponent(mm.name)+"
	"'&v='+mm.vol).then(function(r){return r.json()})"
	".then(function(j){if(j&&j.vol!=null)mm.vol=j.vol;}).catch(function(){});}"
	"document.getElementById('musList').addEventListener('input',function(e){"
	"var s=e.target.closest('[data-mvol]');if(!s)return;"
	"var mi=+s.getAttribute('data-mvol');var mm=musLib[mi];if(!mm)return;"
	"var v=+s.value;mm.vol=v;"
	"var lab=s.parentNode.querySelector('b');if(lab)lab.textContent=v+'%';"
	"if(isPC&&musCur===mm.name)setVolPct(v);"
	"if(volTimer)clearTimeout(volTimer);"
	"volTimer=setTimeout(function(){postVol(mm);},160);});"
	"document.getElementById('musList').addEventListener('change',function(e){"
	"var s=e.target.closest('[data-mvol]');if(!s)return;"
	"var mi=+s.getAttribute('data-mvol');var mm=musLib[mi];if(!mm)return;"
	"if(volTimer)clearTimeout(volTimer);"
	"postVol(mm);});"
	"function readAsB64(blob){return new Promise(function(res,rej){"
	"var rd=new FileReader();rd.onload=function(){"
	"var s=String(rd.result||'');res(s.slice(s.indexOf(',')+1));};"
	"rd.onerror=rej;rd.readAsDataURL(blob);});}"
	"function b64ToBlob(b64,mime){"
	"var bin=atob(b64),arr=new Uint8Array(bin.length);"
	"for(var i=0;i<bin.length;i++)arr[i]=bin.charCodeAt(i);"
	"return new Blob([arr],{type:mime||'application/octet-stream'});}"
	"document.getElementById('musUp').onclick=function(){"
	"document.getElementById('musFile').click();};"
	"document.getElementById('musFile').onchange=function(e){"
	"var f=e.target.files&&e.target.files[0];if(!f)return;"
	"var vv=prompt('这首歌的音量（0~200，100=原始音量）：','100');"
	"if(vv===null){e.target.value='';return;}"
	"vv=parseInt(vv,10);if(isNaN(vv))vv=100;"
	"vv=Math.max(0,Math.min(200,vv));"
	"fetch('/api/music?n='+encodeURIComponent(f.name)+'&v='+vv,"
	"{method:'POST',body:f})"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('上传失败');return;}loadMusic();})"
	".catch(function(){alert('上传失败，确认 OBS 还开着')});"
	"e.target.value='';};"
	"function dl(bl,name){var u=URL.createObjectURL(bl);"
	"var a=document.createElement('a');a.href=u;a.download=name;"
	"document.body.appendChild(a);a.click();"
	"setTimeout(function(){if(a.parentNode)a.parentNode.removeChild(a);"
	"URL.revokeObjectURL(u)},1500);}"
	"function musDl(audio,url,fn){"
	"if(!musLib.length){alert('音乐库是空的');return;}"
	"fetch(url).then(function(r){return r.blob()})"
	".then(function(b){dl(b,fn);}).catch(function(){alert('导出失败');});}"
	"function packName(){var d=new Date();"
	"var m=('0'+(d.getMonth()+1)).slice(-2);var dd=('0'+d.getDate()).slice(-2);"
	"return 'obs-web-remote-'+d.getFullYear()+m+dd+'.zip';}"
	"document.getElementById('musExp').onclick=function(){"
	"musDl(0,'/api/music?action=export&audio=0','obs-music.json');};"
	/* 导出文件包：先把浏览器里保存的本机音频传给插件，再统一打包 */
	"document.getElementById('musPack').onclick=function(){"
	"if(!musLib.length){alert('音乐库是空的');return;}"
	"var chain=Promise.resolve();"
	"musLib.forEach(function(m){if(!m.fs)return;"
	"chain=chain.then(function(){"
	"return getObj(m.name).then(function(o){if(!o)return;"
	"var getf=o.getFile?(permOk(o).then(function(ok){"
	"return ok?o.getFile():null;})):Promise.resolve(o);"
	"return getf.then(function(f){if(!f)return;"
	"return fetch('/api/pack?action=stage&n='+encodeURIComponent(m.name),"
	"{method:'POST',body:f});});});});});"
	"chain.then(function(){return fetch('/api/pack')})"
	".then(function(r){return r.blob()})"
	".then(function(b){dl(b,packName());})"
	".catch(function(){alert('导出失败');});};"
	"var pkCur='',pkIts=[];"
	"function pkShow(on){document.getElementById('pkWrap').hidden=!on;}"
	"function pkLoad(p){"
	"fetch('/api/music?action=lsdir&p='+encodeURIComponent(p||''))"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j)return;"
	"if(j.added){pkShow(0);loadMusic();return;}"
	"pkCur=j.dir||'';pkIts=j.items||[];"
	"document.getElementById('pkDir').value=pkCur;"
	"var box=document.getElementById('pkList');"
	"if(!pkIts.length){box.innerHTML='<div class=\"empty\" "
	"style=\"padding:12px\">这个文件夹里没有 mp3/m4a/wav/ogg/flac</div>';return;}"
	"var h='';"
	"pkIts.forEach(function(it,i){"
	"h+='<div class=\"pit'+(it.t==='d'?' dir':'')+'\" data-pk=\"'+i+'\">"
	"<span class=\"nm\">'+(it.t==='d'?'▸ ':'♪ ')+esc(it.n)+'</span>"
	"<span class=\"sz\">'+(it.t==='f'?fmtSize(it.size):'')+'</span></div>';});"
	"box.innerHTML=h;}).catch(function(){alert('读取文件夹失败');});}"
	"document.getElementById('pkClose').onclick=function(){pkShow(0);};"
	"document.getElementById('pkGo').onclick=function(){"
	"pkLoad(document.getElementById('pkDir').value.trim());};"
	"document.getElementById('pkUp').onclick=function(){"
	"var d=pkCur;while(d.length>1&&(d.slice(-1)==='\\\\'))d=d.slice(0,-1);"
	"var i=d.lastIndexOf('\\\\');"
	"if(i<0){pkLoad('');return;}var up=d.slice(0,i);"
	"if(up.length===2&&up.charAt(1)===':')up=up+'\\\\';"
	"pkLoad(up);};"
	"document.getElementById('pkList').addEventListener('click',function(e){"
	"var it=e.target.closest('[data-pk]');if(!it)return;"
	"var o=pkIts[+it.getAttribute('data-pk')];if(!o)return;"
	"if(o.t==='d'){pkLoad(pkCur+(pkCur.slice(-1)==='\\\\'?'':'\\\\')+o.n);return;}"
	"fetch('/api/music?action=addlocal&p='+encodeURIComponent(o.p))"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('添加失败');return;}pkShow(0);"
	"loadMusic();}).catch(function(){});});"
	"document.getElementById('pkUrlAdd').onclick=function(){"
	"var u=document.getElementById('pkUrl').value.trim();"
	"if(!u){alert('先把音频直链粘进来');return;}"
	"fetch('/api/music?action=addurl&p='+encodeURIComponent(u))"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('链接要 http:// 或 https:// 开头');"
	"return;}document.getElementById('pkUrl').value='';pkShow(0);"
	"loadMusic();}).catch(function(){});};"
	"document.getElementById('musAddLocal').onclick=function(){"
	"if(!window.showOpenFilePicker){"
	"document.getElementById('memFile').click();return;}"
	"window.showOpenFilePicker({multiple:true,types:[{description:'音频',"
	"accept:{'audio/*':['.mp3','.m4a','.aac','.wav','.ogg','.flac']}}]})"
	".then(function(hs){var chain=Promise.resolve();"
	"hs.forEach(function(h){chain=chain.then(function(){"
	"return fetch('/api/music?action=addfs&n='+encodeURIComponent(h.name))"
	".then(function(r){return r.json()}).then(function(j){"
	"if(j&&j.ok)return putHandle(j.name,h);});});});"
	"return chain.then(function(){loadMusic();});})"
	".catch(function(){});};"
	/* 浏览器不支持文件句柄时：同样弹系统选择框，文件内容存本页 IndexedDB，不上传 */
	"document.getElementById('memFile').onchange=function(e){"
	"var fs=e.target.files;if(!fs||!fs.length)return;"
	"var chain=Promise.resolve();"
	"Array.prototype.forEach.call(fs,function(f){chain=chain.then(function(){"
	"return fetch('/api/music?action=addfs&n='+encodeURIComponent(f.name))"
	".then(function(r){return r.json()}).then(function(j){"
	"if(j&&j.ok)return putHandle(j.name,f);});});});"
	"chain.then(function(){loadMusic();});e.target.value='';};"
	"document.getElementById('musImp').onclick=function(){"
	"document.getElementById('impWrap').hidden=false;};"
	"document.getElementById('impCancel').onclick=function(){"
	"document.getElementById('impWrap').hidden=true;};"
	"document.getElementById('impFileBtn').onclick=function(){"
	"document.getElementById('impWrap').hidden=true;"
	"document.getElementById('musImpFile').click();};"
	"document.getElementById('impUrlBtn').onclick=function(){"
	"document.getElementById('impWrap').hidden=true;"
	"var u=prompt('音频直链（http / https，mp3 等）：','');if(!u)return;"
	"fetch('/api/music?action=addurl&p='+encodeURIComponent(u))"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('链接要 http:// 或 https:// 开头');"
	"return;}loadMusic();}).catch(function(){});};"
	"document.getElementById('musImpFile').onchange=function(e){"
	"var f=e.target.files&&e.target.files[0];if(!f)return;"
	"if(/\.zip$/i.test(f.name)){"
	"fetch('/api/pack?action=import',{method:'POST',body:f})"
	".then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok){alert('导入文件包失败');return;}"
	"loadMusic();alert('已导入 '+j.files+' 首音频（已放进插件音乐目录，路径直接用）');})"
	".catch(function(){alert('导入文件包失败');});"
	"e.target.value='';return;}"
	"var rd=new FileReader();rd.onload=function(){"
	"var arr=[];try{var j=JSON.parse(rd.result);"
	"arr=(j&&j.items)?j.items:(Array.isArray(j)?j:null);}catch(err){arr=null;}"
	"if(!arr||!arr.length){alert('这个文件不是音乐库 JSON');return;}"
	"var chain=Promise.resolve();var done=0;"
	"arr.forEach(function(it){chain=chain.then(function(){"
	"if(it.data){var bl=b64ToBlob(it.data);"
	"return fetch('/api/music?n='+encodeURIComponent(it.name)"
	"+(it.vol!=null?'&v='+it.vol:'')+"
	"{method:'POST',body:bl}).then(function(r){return r.json()})"
	".then(function(j){if(j&&j.ok)done++;});}"
	"if(it.fs){return fetch('/api/music?action=addfs&n='"
	"+encodeURIComponent(it.name)).then(function(r){return r.json()})"
	".then(function(j){if(j&&j.ok)done++;});}"
	"if(it.local&&it.p){"
	"return fetch('/api/music?action=addlocal&p='+encodeURIComponent(it.p)"
	"+'&n='+encodeURIComponent(it.name)).then(function(r){return r.json()})"
	".then(function(j){if(!j||!j.ok)return;done++;"
	"if(it.vol!=null&&it.vol!==100)return fetch('/api/music?action=vol&n='"
	"+encodeURIComponent(j.name)+'&v='+it.vol);});}"
	"});});"
	"chain.then(function(){loadMusic();alert('已导入 '+done+' 首');})"
	".catch(function(){alert('导入失败');});};"
	"rd.readAsText(f);e.target.value='';};"
	"if(isPC){document.addEventListener('pointerdown',function(){"
	"if(pa.paused&&pa.getAttribute('src')){var p=pa.play();"
	"if(p&&p.catch)p.catch(function(){});}"
	"musLib.forEach(function(m){if(m.fs)getHandle(m.name).then(function(h){"
	"if(h&&h.requestPermission)"
	"h.requestPermission({mode:'read'}).catch(function(){});});});"
	"}, {passive:true});}"
	"function pptShow(j){"
	"pptPage=(j&&j.ok)?(j.page||0):0;"
	"pptTotal=(j&&j.ok)?(j.total||0):0;"
	"var s=document.getElementById('pptState');"
	"if(typeof pptExt!=='undefined'&&!pptExt){"
	"s.innerHTML='控制中：<b>OBS 内置</b> 演示源';return;}"
	"if(j&&j.ok){s.innerHTML='第 <b>'+(j.page||0)+'</b> / 共 '"
	"+((j.total||0))+' 页';}"
	"else{s.innerHTML='<b>未在放映</b>';}"
	/* 到最后一页就把「下一页」锁住，PowerPoint 再按会直接退出放映 */
	"var nb=document.getElementById('pptNext');"
	"if(nb){var lastP=(pptExt&&pptTotal>0&&pptPage>=pptTotal);"
	"nb.disabled=lastP;}}"
	"var pptPage=0,pptTotal=0;"
	"var pptBusy=false,pptLast=0;"
	"function pptCall(act,btn){"
	"if(pptBusy)return;pptBusy=true;"
	"if(btn){btn.classList.add('hit');"
	"setTimeout(function(){btn.classList.remove('hit')},140);}"
	"api('/api/ppt?action='+act).then(function(r){return r.json()})"
	".then(function(j){pptBusy=false;pptShow(j);})"
	".catch(function(){pptBusy=false;pptShow(null);});}"
	"function pptGo(act,btn){"
	"if(pptExt){pptCall(act,btn);return;}"
	"keyPress(act==='next'?'right':'left',btn);}"
	"document.getElementById('pptPrev').onclick=function(){"
	"pptGo('prev',this);};"
	"document.getElementById('pptNext').onclick=function(){"
	"if(pptExt&&pptTotal>0&&pptPage>=pptTotal){"
	"alert('已经是最后一页了，再按会直接退出放映');return;}"
	"pptGo('next',this);};"
	"document.getElementById('pptReset').onclick=function(){"
	"if(!confirm('确认要复位到第一页吗？'))return;"
	"if(pptExt){pptCall('first',this);}else{keyPress('reset',this);}};"
	"function pptPoll(){"
	"if(document.getElementById('pptView').hidden)return;"
	"if(!pptExt){pptShow(null);return;}"
	"if(pptBusy)return;var now=Date.now();"
	"if(now-pptLast<2500)return;pptLast=now;"
	"api('/api/ppt?action=status').then(function(r){return r.json()})"
	".then(function(j){pptBusy=false;pptShow(j);})"
	".catch(function(){pptShow(null);});}"
	"setInterval(pptPoll,2000);"
	"var curTab='scenes',backTab='scenes';"
	"function fabUpdate(){"
	"var onPpt=!document.getElementById('pptView').hidden;"
	"document.getElementById('fabPpt').hidden=onPpt;}"
	"window.addEventListener('scroll',fabUpdate,{passive:true});"
	"document.getElementById('fabPpt').onclick=function(){setPptExt(!pptExt);};"
	"var pptExt=false;"
	"try{pptExt=localStorage.getItem('obsPptExt')==='1'}catch(e){pptExt=false}"
	"function syncPptExt(){"
	"document.getElementById('pptExt').checked=pptExt;"
	"var hint='';"
	"if(pptExt){hint='当前控制：<b>外部 PowerPoint</b>（需按 F5 放映）"
	"<br>不抢窗口焦点，OBS 画面切走也照样能用';}"
	"else{hint='当前控制：<b>OBS 内置演示源</b>（PDF/PPT 播放器）"
	"<br>勾选上面的「外部PPT」就切去控外面的 PowerPoint';}"
	"document.getElementById('pptHint').innerHTML=hint;"
	"var fab=document.getElementById('fabPpt');"
	"fab.textContent='外部PPT：'+(pptExt?'开':'关');"
	"if(pptExt)fab.classList.add('on');else fab.classList.remove('on');"
	"pptShow(null);}"
	"function setPptExt(v){"
	"pptExt=!!v;"
	"try{localStorage.setItem('obsPptExt',pptExt?'1':'0')}catch(err){}"
	"syncPptExt();if(pptExt)pptLast=0;}"
	"document.getElementById('pptExt').onchange=function(e){"
	"setPptExt(e.target.checked);};"
	"document.getElementById('pptBack').onclick=function(){"
	"showTab(backTab==='ppt'?'scenes':backTab);};"
	"function showTab(t){"
	"if(t!=='ppt'&&curTab==='ppt')backTab=t;"
	"else if(t==='ppt'&&curTab!=='ppt')backTab=curTab;"
	"curTab=t;"
	"Array.prototype.forEach.call(document.querySelectorAll('.tab'),function(x){"
	"if(x.getAttribute('data-tab')===t)x.classList.add('on');"
	"else x.classList.remove('on');});"
	"document.getElementById('scenesView').hidden=(t!=='scenes');"
	"document.getElementById('flowView').hidden=(t!=='flow');"
	"document.getElementById('musicView').hidden=(t!=='music');"
	"document.getElementById('pptView').hidden=(t!=='ppt');"
	"document.getElementById('keybar').hidden=(t==='ppt');"
	"fabUpdate();"
	"if(t==='flow'){renderFlow();}"
	"else if(t==='scenes'){render();}"
	"else if(t==='music'){renderMusic();loadMusic();}"
	"else if(t==='ppt'){pptLast=0;pptPoll();}"
	"}"
	"Array.prototype.forEach.call(document.querySelectorAll('.tab'),"
	"function(b){b.onclick=function(){showTab(b.getAttribute('data-tab'))};});"
	"if(location.hash==='#flow')showTab('flow');"
	"function tick(){api('/api/state').then(function(r){return r.json()})"
	".then(function(j){"
	/* 刚点过场景：别用上一轮旧状态把界面顶回去 */
	"if(j&&state&&optimisticUntil&&Date.now()<optimisticUntil){"
	"var lc=state.current;j.current=lc;"
	"if(j.scenes)j.scenes.forEach(function(x){x.current=(x.name===lc)});}"
	"state=j;render();"
	"if(j&&j.music)musSync(j.music);"
	"if(!document.getElementById('flowView').hidden)renderFlow();"
	"}).catch(function(){})}"
	"syncPptExt();loadFlow();loadMusic();tick();"
	"setInterval(tick,1200);"
	"if(isPhone){['musUp','musImp','musAddLocal','musAddUrl','musExp','musPack',"
	"'musEdit']"
	".forEach(function(id){var e=document.getElementById(id);"
	"if(e)e.hidden=true;});}"
	"</script></body></html>";

static void send_all(SOCKET s, const void *data, size_t len)
{
	const char *p = (const char *)data;
	while (len > 0) {
		int n = send(s, p, (int)len, 0);
		if (n <= 0)
			return;
		p += n;
		len -= (size_t)n;
	}
}

static void send_response(SOCKET s, const char *type,
			  const void *body, size_t len, int code = 200)
{
	char head[512];
	const char *codetxt = code == 200 ? "200 OK" : "404 Not Found";
	int n = snprintf(head, sizeof(head),
			 "HTTP/1.1 %s\r\nContent-Type: %s\r\n"
			 "Content-Length: %zu\r\nCache-Control: no-store\r\n"
			 "Access-Control-Allow-Origin: *\r\n"
			 "Connection: close\r\n\r\n",
			 codetxt, type, len);
	send_all(s, head, (size_t)n);
	if (len)
		send_all(s, body, len);
}

/* ============================ 流程（rundown）存储 ============================ */

/* 存到 %APPDATA%\obs-studio\plugin_config\obs-web-remote\flow.json，
   页面 POST 什么 JSON 就原样存什么，服务端不解析、只负责落盘与回读 */
static std::string config_dir()
{
	const char *appdata = getenv("APPDATA");
	std::string base =
		appdata ? std::string(appdata) : std::string(".");
	base += "\\obs-studio\\plugin_config";
	CreateDirectoryA(base.c_str(), nullptr);
	base += "\\obs-web-remote";
	CreateDirectoryA(base.c_str(), nullptr);
	return base;
}

static std::string flow_file_path()
{
	return config_dir() + "\\flow.json";
}

static std::string read_flow_file()
{
	std::string path = flow_file_path();
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return "{\"items\":[]}";
	std::string out;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		out.append(buf, n);
	fclose(f);
	if (out.empty())
		return "{\"items\":[]}";
	return out;
}

static bool write_flow_file(const std::string &data)
{
	if (data.size() > 256 * 1024)
		return false;
	std::string path = flow_file_path();
	FILE *f = fopen(path.c_str(), "wb");
	if (!f)
		return false;
	bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
	fclose(f);
	return ok;
}

/* ---------------- 流程配乐（音乐库 + 播放指令广播） ----------------
   音乐文件存在 %APPDATA%\obs-studio\plugin_config\obs-web-remote\music\ 里，
   只有电脑端（PC 浏览器）能上传和真正播放；手机端只能发播放/停止指令，
   由电脑端页面收到指令后在电脑上出声，手机自己不出声。 */

static std::string music_dir()
{
	std::string d = config_dir() + "\\music";
	CreateDirectoryA(d.c_str(), nullptr);
	return d;
}

static std::string sanitize_music_name(const std::string &raw)
{
	std::string n = raw;
	for (auto &c : n) {
		if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
		    c == '"' || c == '<' || c == '>' || c == '|' ||
		    c == '\r' || c == '\n')
			c = '_';
	}
	/* 去掉开头结尾的空格与点，防止路径穿越 */
	size_t a = 0, b = n.size();
	while (a < b && (n[a] == ' ' || n[a] == '.'))
		a++;
	while (b > a && (n[b - 1] == ' ' || n[b - 1] == '.'))
		b--;
	n = n.substr(a, b - a);
	if (n.size() > 120)
		n = n.substr(0, 120);
	return n;
}

static std::string music_content_type(const std::string &name)
{
	std::string lower = name;
	for (auto &c : lower) {
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
	}
	auto ends = [&](const char *ext) {
		size_t l = strlen(ext);
		return lower.size() > l &&
		       lower.compare(lower.size() - l, l, ext) == 0;
	};
	if (ends(".mp3")) return "audio/mpeg";
	if (ends(".m4a") || ends(".aac")) return "audio/mp4";
	if (ends(".wav")) return "audio/wav";
	if (ends(".ogg") || ends(".oga")) return "audio/ogg";
	if (ends(".flac")) return "audio/flac";
	return "application/octet-stream";
}

/* 播放指令：seq 一变，电脑端页面就执行一次 play/stop */
static int read_music_vol(const std::string &name);
static std::atomic<int> g_vol_rev{0};

static std::mutex g_play_mtx;
static int g_play_seq = 0;
static std::string g_play_cmd = "stop";
static std::string g_play_name;
static int g_play_vol = 100;

static std::string play_state_json()
{
	std::lock_guard<std::mutex> lk(g_play_mtx);
	int vol = 100;
	if (g_play_cmd == "play" && !g_play_name.empty()) {
		/* 现读，这样播放中在手机上改音量也能马上生效 */
		vol = read_music_vol(g_play_name);
		g_play_vol = vol;
	}
	return "{\"seq\":" + std::to_string(g_play_seq) + ",\"cmd\":\"" +
	       g_play_cmd + "\",\"name\":\"" + g_play_name + "\",\"vol\":" +
	       std::to_string(vol) + ",\"vseq\":" +
	       std::to_string(g_vol_rev.load()) + "}";
}

static void set_play_state(const std::string &cmd, const std::string &name)
{
	std::lock_guard<std::mutex> lk(g_play_mtx);
	g_play_cmd = cmd == "play" ? "play" : "stop";
	g_play_name = g_play_cmd == "play" ? sanitize_music_name(name) : "";
	g_play_vol = g_play_cmd == "play" ? read_music_vol(g_play_name) : 100;
	g_play_seq++;
	blog(LOG_INFO, "[web-remote] 配乐指令：%s %s (音量 %d%%)",
	     g_play_cmd.c_str(), g_play_name.c_str(), g_play_vol);
}

/* 上传：把请求体原样写成 music\<name>；同名覆盖 */
static bool save_music_file(const std::string &name, const std::string &body)
{
	std::string n = sanitize_music_name(name);
	if (n.empty() || n.find('.') == std::string::npos || body.empty())
		return false;
	if (body.size() > 64u * 1024u * 1024u)
		return false;
	std::string path = music_dir() + "\\" + n;
	FILE *f = fopen(path.c_str(), "wb");
	if (!f)
		return false;
	bool ok = fwrite(body.data(), 1, body.size(), f) == body.size();
	fclose(f);
	if (ok)
		blog(LOG_INFO, "[web-remote] 音乐已上传：%s (%zu 字节)",
		     n.c_str(), body.size());
	return ok;
}

static bool read_music_file(const std::string &name, std::string &out)
{
	std::string n = sanitize_music_name(name);
	if (n.empty())
		return false;
	std::string path = music_dir() + "\\" + n;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return false;
	char buf[8192];
	size_t got;
	while ((got = fread(buf, 1, sizeof(buf), f)) > 0)
		out.append(buf, got);
	fclose(f);
	return !out.empty();
}

/* ---------------- 本地引用（不上传、只记路径） ----------------
   存在 %APPDATA%\...\obs-web-remote\music_local.txt，一行一首：
       <音量>\t<库里的名字>\t<本机绝对路径>
   这样导出 JSON 只是一个几十行的清单，不用把音频塞成 base64。 */
struct local_music {
	std::string name;
	std::string path;
	int vol = 100;
};

static std::string music_local_path()
{
	return config_dir() + "\\music_local.txt";
}

static std::vector<local_music> read_local_db()
{
	std::vector<local_music> out;
	FILE *f = fopen(music_local_path().c_str(), "rb");
	if (!f)
		return out;
	std::string s;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		s.append(buf, n);
	fclose(f);
	size_t pos = 0;
	while (pos < s.size()) {
		size_t e = s.find('\n', pos);
		if (e == std::string::npos)
			e = s.size();
		std::string line = s.substr(pos, e - pos);
		pos = e + 1;
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty())
			continue;
		size_t t1 = line.find('\t');
		if (t1 == std::string::npos)
			continue;
		size_t t2 = line.find('\t', t1 + 1);
		if (t2 == std::string::npos)
			continue;
		local_music m;
		m.vol = atoi(line.substr(0, t1).c_str());
		m.name = sanitize_music_name(line.substr(t1 + 1, t2 - t1 - 1));
		m.path = line.substr(t2 + 1);
		if (m.vol < 0)
			m.vol = 0;
		if (m.vol > 200)
			m.vol = 200;
		if (!m.name.empty() && !m.path.empty())
			out.push_back(m);
	}
	return out;
}

static bool write_local_db(const std::vector<local_music> &db)
{
	FILE *f = fopen(music_local_path().c_str(), "wb");
	if (!f)
		return false;
	for (auto &m : db) {
		std::string line = std::to_string(m.vol) + "\t" + m.name + "\t" +
				   m.path + "\n";
		fwrite(line.data(), 1, line.size(), f);
	}
	fclose(f);
	return true;
}

static int local_find(const std::string &name)
{
	std::string n = sanitize_music_name(name);
	auto db = read_local_db();
	for (size_t i = 0; i < db.size(); i++) {
		if (db[i].name == n)
			return (int)i;
	}
	return -1;
}

static bool read_any_file(const std::string &path, std::string &out,
			  size_t limit = 256u * 1024u * 1024u)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return false;
	char buf[65536];
	size_t got;
	while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
		out.append(buf, got);
		if (out.size() > limit) {
			fclose(f);
			return false;
		}
	}
	fclose(f);
	return true;
}

static std::string b64_encode(const std::string &in)
{
	static const char *T =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve((in.size() + 2) / 3 * 4);
	size_t i = 0;
	while (i + 2 < in.size()) {
		unsigned v = ((unsigned char)in[i] << 16) |
			     ((unsigned char)in[i + 1] << 8) |
			     (unsigned char)in[i + 2];
		out += T[(v >> 18) & 63];
		out += T[(v >> 12) & 63];
		out += T[(v >> 6) & 63];
		out += T[v & 63];
		i += 3;
	}
	size_t rest = in.size() - i;
	if (rest == 1) {
		unsigned v = (unsigned char)in[i] << 16;
		out += T[(v >> 18) & 63];
		out += T[(v >> 12) & 63];
		out += "==";
	} else if (rest == 2) {
		unsigned v = ((unsigned char)in[i] << 16) |
			     ((unsigned char)in[i + 1] << 8);
		out += T[(v >> 18) & 63];
		out += T[(v >> 12) & 63];
		out += T[(v >> 6) & 63];
		out += "=";
	}
	return out;
}

static std::string local_path_of(const std::string &name)
{
	std::string n = sanitize_music_name(name);
	auto db = read_local_db();
	for (auto &m : db) {
		if (m.name == n)
			return m.path;
	}
	return "";
}

/* 目标文件的真实尺寸（不在本机就返回 0） */
static long long file_size_of(const std::string &path)
{
	WIN32_FILE_ATTRIBUTE_DATA a;
	if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &a))
		return 0;
	return ((long long)a.nFileSizeHigh << 32) | (long long)a.nFileSizeLow;
}

/* 音乐库列表：music 目录下的文件 + 本地引用 */
static int read_music_vol(const std::string &name);
static bool is_url_path(const std::string &p);
static bool is_fs_path(const std::string &p);

static std::string list_music_json()
{
	std::string pat = music_dir() + "\\*";
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pat.c_str(), &fd);
	std::string out = "{\"items\":[";
	bool first = true;
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			std::string n = fd.cFileName;
			if (n.empty() || n[0] == '.')
				continue;
			/* 音量边车文件 .vol 不算音乐 */
			size_t nl = n.size();
			if (nl > 4 && n.compare(nl - 4, 4, ".vol") == 0)
				continue;
			if (!first)
				out += ",";
			first = false;
			long long sz = ((long long)fd.nFileSizeHigh << 32) |
				       (long long)fd.nFileSizeLow;
			out += "{\"name\":\"" + json_escape(n) + "\",\"size\":" +
			       std::to_string(sz) + ",\"vol\":" +
			       std::to_string(read_music_vol(n)) + "}";
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	}
	for (auto &m : read_local_db()) {
		if (!first)
			out += ",";
		first = false;
		bool url = is_url_path(m.path);
		bool fs = is_fs_path(m.path);
		long long sz = (url || fs) ? 0 : file_size_of(m.path);
		out += "{\"name\":\"" + json_escape(m.name) + "\",\"size\":" +
		       std::to_string(sz) + ",\"vol\":" + std::to_string(m.vol) +
		       ",\"local\":true,\"url\":" + (url ? "true" : "false") +
		       ",\"fs\":" + (fs ? "true" : "false") + ",\"p\":\"" +
		       (fs ? "" : json_escape(m.path)) + "\",\"ok\":" +
		       ((url || fs || sz > 0) ? "true" : "false") + "}";
	}
	out += "]}";
	return out;
}

static bool delete_music_file(const std::string &name)
{
	std::string n = sanitize_music_name(name);
	if (n.empty())
		return false;
	auto db = read_local_db();
	for (size_t i = 0; i < db.size(); i++) {
		if (db[i].name == n) {
			/* 本地引用：只从库里摘掉，不动用户自己的文件 */
			db.erase(db.begin() + (long)i);
			return write_local_db(db);
		}
	}
	std::string dir = music_dir();
	bool ok = DeleteFileA((dir + "\\" + n).c_str()) != 0;
	DeleteFileA((dir + "\\" + n + ".vol").c_str());
	return ok;
}

static bool rename_music_file(const std::string &from, const std::string &to)
{
	std::string a = sanitize_music_name(from);
	std::string b = sanitize_music_name(to);
	if (a.empty() || b.empty() || b.find('.') == std::string::npos)
		return false;
	auto db = read_local_db();
	for (size_t i = 0; i < db.size(); i++) {
		if (db[i].name == a) {
			db[i].name = b;
			return write_local_db(db);
		}
	}
	std::string dir = music_dir();
	bool ok = MoveFileExA((dir + "\\" + a).c_str(),
			      (dir + "\\" + b).c_str(),
			      MOVEFILE_REPLACE_EXISTING) != 0;
	if (ok)
		MoveFileExA((dir + "\\" + a + ".vol").c_str(),
			    (dir + "\\" + b + ".vol").c_str(),
			    MOVEFILE_REPLACE_EXISTING);
	return ok;
}

/* 每首歌的音量（百分比 0~200）存在同目录的 "<文件名>.vol" 纯文本里，
   这样不用解析 JSON，改名/删除时顺手处理同名 .vol 即可 */
static int read_music_vol(const std::string &name)
{
	std::string n = sanitize_music_name(name);
	if (n.empty())
		return 100;
	for (auto &m : read_local_db()) {
		if (m.name == n)
			return m.vol;
	}
	std::string path = music_dir() + "\\" + n + ".vol";
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return 100;
	char buf[32] = {};
	size_t got = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	if (!got)
		return 100;
	int v = atoi(buf);
	if (v < 0)
		v = 0;
	if (v > 200)
		v = 200;
	return v;
}

static bool write_music_vol(const std::string &name, int vol)
{
	std::string n = sanitize_music_name(name);
	if (n.empty())
		return false;
	if (vol < 0)
		vol = 0;
	if (vol > 200)
		vol = 200;
	auto db = read_local_db();
	for (auto &m : db) {
		if (m.name == n) {
			m.vol = vol;
			bool ok = write_local_db(db);
			if (ok)
				g_vol_rev.fetch_add(1);
			return ok;
		}
	}
	std::string path = music_dir() + "\\" + n + ".vol";
	if (vol == 100) {
		DeleteFileA(path.c_str());
		g_vol_rev.fetch_add(1);
		return true;
	}
	FILE *f = fopen(path.c_str(), "wb");
	if (!f)
		return false;
	std::string s = std::to_string(vol);
	bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
	fclose(f);
	g_vol_rev.fetch_add(1);
	return ok;
}

/* ---------------- 往库里加一条本地引用 ---------------- */
static std::string add_local_music(const std::string &rawpath,
				   const std::string &want)
{
	std::string path = rawpath;
	/* 去掉 Windows 复制路径常见的首尾引号 */
	while (!path.empty() && (path.front() == '"' || path.front() == ' '))
		path.erase(path.begin());
	while (!path.empty() &&
	       (path.back() == '"' || path.back() == ' ' || path.back() == '\r' ||
		path.back() == '\n'))
		path.pop_back();
	if (path.empty())
		return "";
	if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES)
		return "";
	if (music_content_type(path) == "application/octet-stream")
		return "";

	std::string base = want.empty() ? path : want;
	size_t s1 = base.find_last_of("\\/");
	if (s1 != std::string::npos && want.empty())
		base = base.substr(s1 + 1);
	std::string n = sanitize_music_name(base);
	if (n.empty() || n.find('.') == std::string::npos)
		return "";

	auto db = read_local_db();
	auto exists = [&](const std::string &t) {
		for (auto &m : db)
			if (m.name == t)
				return true;
		return GetFileAttributesA((music_dir() + "\\" + t).c_str()) !=
		       INVALID_FILE_ATTRIBUTES;
	};
	if (exists(n)) {
		std::string stem = n, ext;
		size_t dot = n.find_last_of('.');
		if (dot != std::string::npos) {
			stem = n.substr(0, dot);
			ext = n.substr(dot);
		}
		for (int k = 2; k < 999; k++) {
			std::string t = stem + " (" + std::to_string(k) + ")" + ext;
			if (!exists(t)) {
				n = t;
				break;
			}
		}
	}
	local_music m;
	m.name = n;
	m.path = path;
	m.vol = 100;
	db.push_back(m);
	if (!write_local_db(db))
		return "";
	blog(LOG_INFO, "[web-remote] 引用本地音乐：%s -> %s", n.c_str(),
	     path.c_str());
	return n;
}

/* ---------------- 网络链接的音乐（直链 mp3 等） ----------------
   播放时由插件用 WinHTTP 拉下来再本地转发：这样 <audio> 是同源，
   手机遥控、Web Audio 音量增益都跟本地文件一样正常。 */
static bool is_url_path(const std::string &p)
{
	return p.size() > 7 && (p.compare(0, 7, "http://") == 0 ||
				p.compare(0, 8, "https://") == 0);
}

/* 这种条目靠电脑页面的文件句柄播放（浏览器安全限制拿不到绝对路径） */
static bool is_fs_path(const std::string &p)
{
	return p == "fs:";
}

/* 往库里加一条"浏览器句柄"条目：只存名字和音量，音频留在原位置 */
static std::string add_local_fs(const std::string &want)
{
	std::string n = sanitize_music_name(want);
	if (n.empty() || n.find('.') == std::string::npos)
		return "";
	auto db = read_local_db();
	auto exists = [&](const std::string &t) {
		for (auto &m : db)
			if (m.name == t)
				return true;
		return GetFileAttributesA((music_dir() + "\\" + t).c_str()) !=
		       INVALID_FILE_ATTRIBUTES;
	};
	if (exists(n)) {
		std::string stem = n, ext;
		size_t dot = n.find_last_of('.');
		if (dot != std::string::npos) {
			stem = n.substr(0, dot);
			ext = n.substr(dot);
		}
		for (int k = 2; k < 999; k++) {
			std::string t = stem + " (" + std::to_string(k) + ")" + ext;
			if (!exists(t)) {
				n = t;
				break;
			}
		}
	}
	local_music m;
	m.name = n;
	m.path = "fs:";
	m.vol = 100;
	db.push_back(m);
	if (!write_local_db(db))
		return "";
	blog(LOG_INFO, "[web-remote] 添加本机文件（句柄方式）：%s", n.c_str());
	return n;
}

static bool http_get(const std::string &url, std::string &out, size_t limit)
{
	int wlen = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), (int)url.size(),
				       nullptr, 0);
	if (wlen <= 0)
		return false;
	std::wstring w;
	w.resize((size_t)wlen);
	MultiByteToWideChar(CP_UTF8, 0, url.c_str(), (int)url.size(), &w[0],
			    wlen);

	URL_COMPONENTS uc;
	ZeroMemory(&uc, sizeof(uc));
	uc.dwStructSize = sizeof(uc);
	wchar_t host[256] = {};
	wchar_t path[2048] = {};
	uc.lpszHostName = host;
	uc.dwHostNameLength = 255;
	uc.lpszUrlPath = path;
	uc.dwUrlPathLength = 2047;
	if (!WinHttpCrackUrl(w.c_str(), (DWORD)w.size(), 0, &uc))
		return false;
	if (!uc.lpszHostName || !host[0] || !path[0])
		return false;
	bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;

	HINTERNET hs = WinHttpOpen(L"obs-web-remote/1.0",
				   WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
				   WINHTTP_NO_PROXY_NAME,
				   WINHTTP_NO_PROXY_BYPASS, 0);
	if (!hs)
		return false;
	HINTERNET hc = WinHttpConnect(hs, host, uc.nPort, 0);
	HINTERNET hr = nullptr;
	if (hc) {
		hr = WinHttpOpenRequest(hc, L"GET", path, nullptr,
					WINHTTP_NO_REFERER,
					WINHTTP_DEFAULT_ACCEPT_TYPES,
					https ? WINHTTP_FLAG_SECURE : 0);
	}
	bool ok = false;
	if (hr &&
	    WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
			       WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
	    WinHttpReceiveResponse(hr, nullptr)) {
		DWORD code = 0;
		DWORD cl = sizeof(code);
		WinHttpQueryHeaders(hr,
				    WINHTTP_QUERY_STATUS_CODE |
					    WINHTTP_QUERY_FLAG_NUMBER,
				    WINHTTP_HEADER_NAME_BY_INDEX, &code, &cl,
				    WINHTTP_NO_HEADER_INDEX);
		if (code == 200) {
			ok = true;
			for (;;) {
				DWORD avail = 0;
				if (!WinHttpQueryDataAvailable(hr, &avail) ||
				    avail == 0)
					break;
				std::string buf;
				buf.resize(avail);
				DWORD got = 0;
				if (!WinHttpReadData(hr, &buf[0], avail, &got) ||
				    got == 0)
					break;
				out.append(buf.data(), got);
				if (out.size() > limit) {
					ok = false;
					break;
				}
			}
			if (out.empty())
				ok = false;
		}
	}
	if (hr)
		WinHttpCloseHandle(hr);
	if (hc)
		WinHttpCloseHandle(hc);
	WinHttpCloseHandle(hs);
	if (!ok)
		out.clear();
	return ok;
}

static std::string add_local_url(const std::string &rawurl)
{
	std::string u = rawurl;
	while (!u.empty() && (u.front() == '"' || u.front() == ' '))
		u.erase(u.begin());
	while (!u.empty() && (u.back() == '"' || u.back() == ' ' ||
			      u.back() == '\r' || u.back() == '\n'))
		u.pop_back();
	if (!is_url_path(u))
		return "";
	/* 名字取链接最后一段 */
	std::string fname = u;
	size_t q = fname.find('?');
	if (q != std::string::npos)
		fname = fname.substr(0, q);
	size_t sl = fname.find_last_of('/');
	if (sl != std::string::npos)
		fname = fname.substr(sl + 1);
	if (fname.empty())
		fname = "链接音乐";
	std::string n = sanitize_music_name(fname);
	if (n.empty())
		return "";

	auto db = read_local_db();
	auto exists = [&](const std::string &t) {
		for (auto &m : db)
			if (m.name == t)
				return true;
		return GetFileAttributesA((music_dir() + "\\" + t).c_str()) !=
		       INVALID_FILE_ATTRIBUTES;
	};
	if (exists(n)) {
		std::string stem = n, ext;
		size_t dot = n.find_last_of('.');
		if (dot != std::string::npos) {
			stem = n.substr(0, dot);
			ext = n.substr(dot);
		}
		for (int k = 2; k < 999; k++) {
			std::string t = stem + " (" + std::to_string(k) + ")" + ext;
			if (!exists(t)) {
				n = t;
				break;
			}
		}
	}
	local_music m;
	m.name = n;
	m.path = u;
	m.vol = 100;
	db.push_back(m);
	if (!write_local_db(db))
		return "";
	blog(LOG_INFO, "[web-remote] 添加网络音乐：%s -> %s", n.c_str(), u.c_str());
	return n;
}

/* ---------------- 目录浏览（点选本地音乐，不用手打路径） ---------------- */
static std::string list_dir_json(const std::string &raw)
{
	std::string d = raw;
	while (!d.empty() && (d.front() == '"' || d.front() == ' '))
		d.erase(d.begin());
	while (!d.empty() && (d.front() == '"' || d.front() == ' '))
		d.erase(d.begin());
	while (!d.empty() && (d.back() == '"' || d.back() == ' ' ||
			      d.back() == '\r' || d.back() == '\n'))
		d.pop_back();
	if (d.empty()) {
		const char *up = getenv("USERPROFILE");
		std::string base = up ? std::string(up) : std::string("C:\\");
		if (GetFileAttributesA((base + "\\Music").c_str()) !=
		    INVALID_FILE_ATTRIBUTES)
			d = base + "\\Music";
		else
			d = base;
	}
	/* 传进来就是一个文件：直接当选中处理 */
	DWORD attr = GetFileAttributesA(d.c_str());
	if (attr != INVALID_FILE_ATTRIBUTES &&
	    !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
		size_t s1 = d.find_last_of('\\');
		std::string dir = s1 == std::string::npos ? d : d.substr(0, s1);
		std::string added = add_local_music(d, "");
		return "{\"dir\":\"" + json_escape(dir) + "\",\"added\":\"" +
		       json_escape(added) + "\",\"items\":[]}";
	}

	std::string pat = d;
	if (!pat.empty() && pat.back() != '\\')
		pat += "\\";
	std::string out = "{\"dir\":\"" + json_escape(d) + "\",\"items\":[";
	bool first = true;
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA((pat + "*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			std::string n = fd.cFileName;
			if (n.empty() || n == "." || n == "..")
				continue;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
				if (!first)
					out += ",";
				first = false;
				out += "{\"t\":\"d\",\"n\":\"" + json_escape(n) +
				       "\"}";
				continue;
			}
			if (music_content_type(n) == "application/octet-stream")
				continue;
			if (!first)
				out += ",";
			first = false;
			long long sz = ((long long)fd.nFileSizeHigh << 32) |
				       (long long)fd.nFileSizeLow;
			out += "{\"t\":\"f\",\"n\":\"" + json_escape(n) +
			       "\",\"p\":\"" + json_escape(pat + n) +
			       "\",\"size\":" + std::to_string(sz) + "}";
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	}
	out += "]}";
	return out;
}

/* ---------------- 音乐导出（清单 / 含音频 / 文件包） ---------------- */
static std::string music_json(bool with_audio)
{
	std::string out = "{\"kind\":\"obs-web-remote-music\",\"version\":2,"
			  "\"items\":[";
	bool first = true;
	auto push = [&](const std::string &name, int vol,
			const std::string &path, bool local) {
		if (!first)
			out += ",";
		first = false;
		out += "{\"name\":\"" + json_escape(name) + "\",\"vol\":" +
		       std::to_string(vol);
		if (local) {
			out += ",\"local\":true";
			if (is_fs_path(path))
				out += ",\"fs\":true";
			else
				out += ",\"p\":\"" + json_escape(path) + "\"";
		}
		if (with_audio) {
			std::string data;
			std::string src =
				local ? path : (music_dir() + "\\" + name);
			if (read_any_file(src, data, 160u * 1024u * 1024u))
				out += ",\"data\":\"" + b64_encode(data) + "\"";
		}
		out += "}";
	};

	std::string pat = music_dir() + "\\*";
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pat.c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			std::string n = fd.cFileName;
			if (n.empty() || n[0] == '.')
				continue;
			size_t nl = n.size();
			if (nl > 4 && n.compare(nl - 4, 4, ".vol") == 0)
				continue;
			push(n, read_music_vol(n), "", false);
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	}
	for (auto &m : read_local_db())
		push(m.name, m.vol, m.path, true);
	out += "]}";
	return out;
}

static void zip16(std::string &s, unsigned v)
{
	s += (char)(v & 0xff);
	s += (char)((v >> 8) & 0xff);
}

static void zip32(std::string &s, unsigned v)
{
	zip16(s, v & 0xffff);
	zip16(s, v >> 16);
}

static unsigned crc32_buf(const std::string &d)
{
	static unsigned tbl[256];
	static bool init = false;
	if (!init) {
		for (unsigned i = 0; i < 256; i++) {
			unsigned c = i;
			for (int k = 0; k < 8; k++)
				c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
			tbl[i] = c;
		}
		init = true;
	}
	unsigned c = 0xFFFFFFFFu;
	for (size_t i = 0; i < d.size(); i++) {
		c = tbl[(c ^ (unsigned char)d[i]) & 0xff] ^ (c >> 8);
	}
	return c ^ 0xFFFFFFFFu;
}

/* 只做存储（不压缩）的 zip，够用且不依赖外部库。
   second 若是 "\x01MEM" 开头则当作内存内容，否则当文件路径读 */
static std::string make_zip(const std::vector<std::pair<std::string, std::string>>
				    &files)
{
	std::string out;
	struct cen {
		std::string name;
		unsigned crc, size, off;
	};
	std::vector<cen> cd;
	for (auto &e : files) {
		std::string data;
		const std::string &v = e.second;
		if (v.size() >= 4 && v.compare(0, 4, "\x01MEM") == 0) {
			data = v.substr(4);
		} else if (!read_any_file(v, data, 512u * 1024u * 1024u)) {
			continue;
		}
		cen c;
		c.name = e.first;
		c.crc = crc32_buf(data);
		c.size = (unsigned)data.size();
		c.off = (unsigned)out.size();
		zip32(out, 0x04034b50u);
		zip16(out, 20);
		zip16(out, 0x0800);
		zip16(out, 0);
		zip16(out, 0);
		zip16(out, 0);
		zip32(out, c.crc);
		zip32(out, c.size);
		zip32(out, c.size);
		zip16(out, (unsigned)c.name.size());
		zip16(out, 0);
		out += c.name;
		out += data;
		cd.push_back(c);
	}
	unsigned cdstart = (unsigned)out.size();
	for (auto &c : cd) {
		zip32(out, 0x02014b50u);
		zip16(out, 20);
		zip16(out, 20);
		zip16(out, 0x0800);
		zip16(out, 0);
		zip16(out, 0);
		zip16(out, 0);
		zip32(out, c.crc);
		zip32(out, c.size);
		zip32(out, c.size);
		zip16(out, (unsigned)c.name.size());
		zip16(out, 0);
		zip16(out, 0);
		zip16(out, 0);
		zip16(out, 0);
		zip32(out, 0);
		zip32(out, c.off);
		out += c.name;
	}
	unsigned cdsize = (unsigned)out.size() - cdstart;
	zip32(out, 0x06054b50u);
	zip16(out, 0);
	zip16(out, 0);
	zip16(out, (unsigned)cd.size());
	zip16(out, (unsigned)cd.size());
	zip32(out, cdsize);
	zip32(out, cdstart);
	zip16(out, 0);
	return out;
}

/* 整个工程包：flow.json + 音乐清单 + 上传的歌 + 引用的本地歌 */
/* 打包区（页面把浏览器里的音频先传到这里，打完包就清） */
static std::string pack_tmp_dir()
{
	const char *tmp = getenv("TEMP");
	std::string d = tmp ? std::string(tmp) : std::string(".");
	d += "\\obs-web-remote_pack";
	CreateDirectoryA(d.c_str(), nullptr);
	return d;
}

static bool pack_stage_file(const std::string &name, const std::string &body)
{
	std::string n = sanitize_music_name(name);
	if (n.empty() || body.empty())
		return false;
	FILE *f = fopen((pack_tmp_dir() + "\\" + n).c_str(), "wb");
	if (!f)
		return false;
	bool ok = fwrite(body.data(), 1, body.size(), f) == body.size();
	fclose(f);
	return ok;
}

static void pack_clear_stage()
{
	std::string d = pack_tmp_dir();
	std::string pat = d + "\\*";
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pat.c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			DeleteFileA((d + "\\" + fd.cFileName).c_str());
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	}
}

/* 包里的清单：一行一首  <音量>\t<名字>\t<类型> */
static std::string pack_manifest_txt()
{
	std::string out;
	std::string pat = music_dir() + "\\*";
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pat.c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			std::string n = fd.cFileName;
			if (n.empty() || n[0] == '.')
				continue;
			size_t nl = n.size();
			if (nl > 4 && n.compare(nl - 4, 4, ".vol") == 0)
				continue;
			out += std::to_string(read_music_vol(n)) + "\t" + n +
			       "\tmusic\n";
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	}
	for (auto &m : read_local_db()) {
		std::string kind = is_url_path(m.path)
					   ? "url"
					   : (is_fs_path(m.path) ? "fs" : "local");
		out += std::to_string(m.vol) + "\t" + m.name + "\t" + kind + "\t" +
		       m.path + "\n";
	}
	return out;
}

/* 整个工程包：flow.json + 清单 + 所有音频（统一放 music/，导入后落在插件目录里，
   路径一定可用） */
static std::string music_pack_zip()
{
	std::vector<std::pair<std::string, std::string>> fs;
	fs.push_back({"flow.json", flow_file_path()});
	fs.push_back({"music.json", "\x01MEM" + music_json(false)});
	fs.push_back({"music.txt", "\x01MEM" + pack_manifest_txt()});

	auto add_audio_dir = [&](const std::string &dir) {
		std::string pat = dir + "\\*";
		WIN32_FIND_DATAA fd;
		HANDLE h = FindFirstFileA(pat.c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return;
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			std::string n = fd.cFileName;
			if (n.empty() || n[0] == '.')
				continue;
			size_t nl = n.size();
			if (nl > 4 && n.compare(nl - 4, 4, ".vol") == 0)
				continue;
			fs.push_back({"music/" + n, dir + "\\" + n});
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	};
	add_audio_dir(pack_tmp_dir()); /* 页面刚传上来的本机/句柄音频 */
	add_audio_dir(music_dir());

	for (auto &m : read_local_db()) {
		if (is_url_path(m.path) || is_fs_path(m.path))
			continue;
		fs.push_back({"music/" + m.name, m.path});
	}
	return make_zip(fs);
}

/* 导入文件包：解到临时目录 → 所有音频落进插件音乐目录 → 按清单恢复名字/音量 */
static std::string pack_import(const std::string &zipbody)
{
	if (zipbody.size() < 64)
		return "{\"ok\":false}";
	std::string base = pack_tmp_dir();
	std::string zpath = base + "\\_import.zip";
	FILE *f = fopen(zpath.c_str(), "wb");
	if (!f)
		return "{\"ok\":false}";
	fwrite(zipbody.data(), 1, zipbody.size(), f);
	fclose(f);

	std::string outdir = base + "\\_import";
	/* 先用 tar 解（Windows 自带 bsdtar，认得 deflate 压缩的 zip） */
	std::string tarExe = "C:\\Windows\\System32\\tar.exe";
	if (GetFileAttributesA(tarExe.c_str()) == INVALID_FILE_ATTRIBUTES)
		tarExe = "tar.exe";
	std::string cmd = "\"" + tarExe + "\" -xf \"" + zpath + "\" -C \"" +
			  outdir + "\"";
	CreateDirectoryA(outdir.c_str(), nullptr);
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;
	ZeroMemory(&si, sizeof(si));
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	ZeroMemory(&pi, sizeof(pi));
	bool ran = false;
	if (CreateProcessA(nullptr, (char *)cmd.c_str(), nullptr, nullptr, FALSE,
			   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, 30000);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		ran = true;
	}

	int copied = 0;
	if (ran) {
		/* 音频统一落到插件音乐目录 */
		std::string mdir = outdir + "\\music";
		std::string pat = mdir + "\\*";
		WIN32_FIND_DATAA fd;
		HANDLE h = FindFirstFileA(pat.c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE) {
			do {
				if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					continue;
				std::string n = fd.cFileName;
				if (n.empty() || n[0] == '.')
					continue;
				size_t nl = n.size();
				if (nl > 4 && n.compare(nl - 4, 4, ".vol") == 0)
					continue;
				if (CopyFileA((mdir + "\\" + n).c_str(),
					      (music_dir() + "\\" + n).c_str(),
					      FALSE))
					copied++;
			} while (FindNextFileA(h, &fd));
			FindClose(h);
		}

		/* 按清单恢复音量 / 链接 / 句柄条目 */
		std::string man;
		if (read_any_file(outdir + "\\music.txt", man, 4u * 1024u * 1024u)) {
			size_t pos = 0;
			while (pos < man.size()) {
				size_t e = man.find('\n', pos);
				if (e == std::string::npos)
					e = man.size();
				std::string line = man.substr(pos, e - pos);
				pos = e + 1;
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				if (line.empty())
					continue;
				size_t t1 = line.find('\t');
				if (t1 == std::string::npos)
					continue;
				size_t t2 = line.find('\t', t1 + 1);
				if (t2 == std::string::npos)
					continue;
				int vol = atoi(line.substr(0, t1).c_str());
				std::string name = line.substr(t1 + 1, t2 - t1 - 1);
				size_t t3 = line.find('\t', t2 + 1);
				std::string kind = t3 == std::string::npos
							   ? line.substr(t2 + 1)
							   : line.substr(t2 + 1,
									 t3 - t2 - 1);
				std::string rest = t3 == std::string::npos
							   ? std::string()
							   : line.substr(t3 + 1);
				if (kind == "url") {
					if (!rest.empty())
						add_local_url(rest);
				} else if (kind == "fs") {
					add_local_fs(name);
				} else if (GetFileAttributesA(
						   (music_dir() + "\\" + name)
							   .c_str()) ==
					   INVALID_FILE_ATTRIBUTES) {
					/* 包里没有这个文件，又不在本机：只留名字，后面会显示找不到 */
					if (!rest.empty() && kind == "local")
						add_local_music(rest, name);
				} else if (kind == "local") {
					/* 音频已经从包里落进音乐目录，
					   同名的"路径引用"要去掉，否则列表里会重两行 */
					auto db = read_local_db();
					for (size_t i = 0; i < db.size(); i++) {
						if (db[i].name == name) {
							db.erase(db.begin() +
								 (long)i);
							write_local_db(db);
							break;
						}
					}
				}
				write_music_vol(name, vol);
			}
		}
	}

	DeleteFileA(zpath.c_str());
	/* 删解压出来的东西 */
	std::string delcmd = "cmd.exe /c rmdir /s /q \"" + outdir + "\"";
	STARTUPINFOA si2;
	PROCESS_INFORMATION pi2;
	ZeroMemory(&si2, sizeof(si2));
	si2.cb = sizeof(si2);
	si2.dwFlags = STARTF_USESHOWWINDOW;
	si2.wShowWindow = SW_HIDE;
	ZeroMemory(&pi2, sizeof(pi2));
	if (CreateProcessA(nullptr, (char *)delcmd.c_str(), nullptr, nullptr,
			   FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si2, &pi2)) {
		WaitForSingleObject(pi2.hProcess, 8000);
		CloseHandle(pi2.hProcess);
		CloseHandle(pi2.hThread);
	}
	blog(LOG_INFO, "[web-remote] 导入文件包：%d 个音频落进音乐目录", copied);
	return "{\"ok\":true,\"files\":" + std::to_string(copied) + "}";
}

/* ---------------- PPT 远程翻页（调 PowerPoint 的 COM，路线 3b） ----------------
   网页按钮 → 起一个极小的解释器进程（优先 cscript + VBScript，约 100~200ms；
   VBScript 被系统禁用时回退 Windows PowerShell + 同一套 COM）→ 用
   SlideShowWindows.Item(1).View 执行 Next()/Previous()，再回读 CurrentShowPosition。

   好处：不抢窗口焦点、不需要 PPT 停在屏幕最前，OBS 输出画面完全不受影响。
   前提：PowerPoint 已按 F5 进入放映，且与 OBS 在同一个桌面会话里。 */

static std::string trim_str(const std::string &s)
{
	size_t a = 0, b = s.size();
	while (a < b && (unsigned char)s[a] <= 32)
		a++;
	while (b > a && (unsigned char)s[b - 1] <= 32)
		b--;
	return s.substr(a, b - a);
}

/* 起一个隐藏的控制台子进程，抓它的 stdout，最多等 timeout_ms */
static std::string run_capture(const std::string &cmdline, DWORD timeout_ms)
{
	SECURITY_ATTRIBUTES sa = {};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE rd = nullptr, wr = nullptr;
	if (!CreatePipe(&rd, &wr, &sa, 0))
		return std::string();
	SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOA si = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	si.hStdOutput = wr;
	si.hStdError = wr;
	si.hStdInput = nullptr;

	std::vector<char> cmd(cmdline.begin(), cmdline.end());
	cmd.push_back('\0');

	PROCESS_INFORMATION pi = {};
	BOOL ok = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE,
				 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
	CloseHandle(wr);
	if (!ok) {
		CloseHandle(rd);
		return std::string();
	}

	if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT)
		TerminateProcess(pi.hProcess, 1);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);

	std::string out;
	DWORD avail = 0, got = 0;
	char buf[1000];
	while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) &&
	       avail > 0) {
		if (!ReadFile(rd, buf, sizeof(buf), &got, nullptr) || got == 0)
			break;
		out.append(buf, got);
	}
	CloseHandle(rd);
	return trim_str(out);
}

static std::string run_ppt_action(const std::string &action, int slide)
{
	static std::mutex mtx;
	std::lock_guard<std::mutex> lk(mtx);

	/* 一次只跑一个，避免连着点两下时两个进程抢同一个 COM 对象 */
	std::string act = action;
	if (act != "next" && act != "prev" && act != "status" &&
	    act != "goto" && act != "first" && act != "last")
		act = "status";
	if (slide < 1)
		slide = 0;

	std::string out;

	char *vbs = obs_module_file("ppt-remote.vbs");
	if (vbs) {
		std::string cs = "C:\\Windows\\System32\\cscript.exe";
		if (GetFileAttributesA(cs.c_str()) == INVALID_FILE_ATTRIBUTES)
			cs = "cscript.exe";
		std::string cmd = "\"" + cs + "\" //nologo \"" +
				  std::string(vbs) + "\" " + act;
		if (slide > 0)
			cmd += " " + std::to_string(slide);
		out = run_capture(cmd, 6000);
		bfree(vbs);
	}

	if (out.find("\"ok\"") == std::string::npos) {
		char *ps = obs_module_file("ppt-remote.ps1");
		if (ps) {
			std::string exe =
				"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
			if (GetFileAttributesA(exe.c_str()) ==
			    INVALID_FILE_ATTRIBUTES)
				exe = "powershell.exe";
			std::string cmd = "\"" + exe +
					  "\" -NoProfile -NonInteractive"
					  " -ExecutionPolicy Bypass -File \"" +
					  std::string(ps) + "\" -Action " + act;
			if (slide > 0)
				cmd += " -Slide " + std::to_string(slide);
			out = run_capture(cmd, 12000);
			bfree(ps);
		}
	}

	size_t a = out.find('{'), b = out.rfind('}');
	if (a == std::string::npos || b == std::string::npos || b < a)
		return "{\"ok\":false,\"err\":\"helper_failed\"}";
	return out.substr(a, b - a + 1);
}

/* 从头部里取 Content-Length（大小写都认） */
static size_t header_content_length(const std::string &req)
{
	size_t pos = req.find("\r\nContent-Length:");
	if (pos == std::string::npos)
		pos = req.find("\r\ncontent-length:");
	if (pos == std::string::npos)
		return 0;
	pos += 17;
	while (pos < req.size() && (req[pos] == ' ' || req[pos] == '\t'))
		pos++;
	size_t end = pos;
	while (end < req.size() && req[end] >= '0' && req[end] <= '9')
		end++;
	return end > pos ? (size_t)strtoul(req.substr(pos, end - pos).c_str(),
					   nullptr, 10)
			 : 0;
}

static void handle_client(SOCKET s)
{
	std::string req;
	char buf[4096];
	while (req.find("\r\n\r\n") == std::string::npos) {
		int n = recv(s, buf, sizeof(buf), 0);
		if (n <= 0)
			break;
		req.append(buf, (size_t)n);
		if (req.size() > 65536)
			break;
	}

	size_t sp1 = req.find(' ');
	if (sp1 == std::string::npos) {
		send_response(s, "text/plain", "bad request", 11, 404);
		return;
	}
	size_t sp2 = req.find(' ', sp1 + 1);
	std::string method = req.substr(0, sp1);
	std::string url = req.substr(sp1 + 1, sp2 - sp1 - 1);

	/* 拆分路径与查询串 */
	std::string path = url, query;
	size_t qm = url.find('?');
	if (qm != std::string::npos) {
		path = url.substr(0, qm);
		query = url.substr(qm + 1);
	}

	/* POST 的话还要把 body 读全（上传音乐放宽到 64MB） */
	std::string body;
	if (method == "POST") {
		size_t limit = (path == "/api/music" || path == "/api/pack")
				       ? 256u * 1024u * 1024u
				       : 256u * 1024u;
		size_t hdrEnd = req.find("\r\n\r\n");
		if (hdrEnd != std::string::npos) {
			body = req.substr(hdrEnd + 4);
			size_t want = header_content_length(req);
			if (want > limit)
				want = limit;
			while (body.size() < want) {
				int n = recv(s, buf, sizeof(buf), 0);
				if (n <= 0)
					break;
				body.append(buf, (size_t)n);
			}
		}
	}

	auto param = [&](const char *key) -> std::string {
		std::string k = std::string(key) + "=";
		size_t pos = 0;
		while (pos < query.size()) {
			size_t amp = query.find('&', pos);
			std::string kv = query.substr(
				pos, amp == std::string::npos
					     ? std::string::npos
					     : amp - pos);
			if (kv.compare(0, k.size(), k) == 0)
				return url_decode(kv.substr(k.size()));
			if (amp == std::string::npos)
				break;
			pos = amp + 1;
		}
		return std::string();
	};

	if (path == "/" || path == "/index.html") {
		send_response(s, "text/html; charset=utf-8", PAGE_HTML,
			      strlen(PAGE_HTML));
	} else if (path == "/api/state") {
		/* 把音乐状态并进来，手机端每轮只发一个请求，
		   慢网络下也不会两路轮询互相排队 */
		std::string j = build_state_json();
		if (!j.empty() && j[j.size() - 1] == '}')
			j.erase(j.size() - 1);
		j += ",\"music\":";
		j += play_state_json();
		j += "}";
		send_response(s, "application/json; charset=utf-8", j.data(),
			      j.size());
	} else if (path == "/api/scene") {
		std::string name = param("name");
		bool ok = !name.empty() && switch_scene(name);
		std::string j = ok ? "{\"ok\":true}" : "{\"ok\":false}";
		send_response(s, "application/json; charset=utf-8", j.data(),
			      j.size());
	} else if (path == "/api/visible") {
		std::string scene = param("scene");
		std::string source = param("source");
		bool vis = param("visible") == "1";
		bool ok = !scene.empty() && !source.empty() &&
			  set_source_visible(scene, source, vis);
		std::string j = ok ? "{\"ok\":true}" : "{\"ok\":false}";
		send_response(s, "application/json; charset=utf-8", j.data(),
			      j.size());
	} else if (path == "/api/flow") {
		if (method == "POST") {
			bool ok = write_flow_file(body);
			const char *j = ok ? "{\"ok\":true}" : "{\"ok\":false}";
			send_response(s, "application/json; charset=utf-8", j,
				      strlen(j));
		} else {
			std::string f = read_flow_file();
			send_response(s, "application/json; charset=utf-8",
				      f.data(), f.size());
		}
	} else if (path == "/api/key") {
		std::string k = param("k");
		std::string how = "none";
		if (k == "left" || k == "prev")
			how = send_arrow_action(0);
		else if (k == "right" || k == "next")
			how = send_arrow_action(1);
		else if (k == "reset")
			how = send_internal_reset();
		std::string j = "{\"ok\":" +
				std::string(how == "none" ? "false" : "true") +
				",\"via\":\"" + how + "\"}";
		send_response(s, "application/json; charset=utf-8", j.data(),
			      j.size());
	} else if (path == "/api/ppt") {
		std::string action = param("action");
		int slide = atoi(param("n").c_str());
		std::string j = run_ppt_action(
			action.empty() ? std::string("status") : action, slide);
		send_response(s, "application/json; charset=utf-8", j.data(),
			      j.size());
	} else if (path == "/api/music") {
		std::string action = param("action");
		std::string name = param("n");
		if (method == "POST") {
			bool ok = save_music_file(name, body);
			std::string vs = param("v");
			if (ok && !vs.empty())
				write_music_vol(name, atoi(vs.c_str()));
			std::string j = ok ? "{\"ok\":true,\"name\":\"" +
						    sanitize_music_name(name) +
						    "\",\"vol\":" +
						    std::to_string(
							    read_music_vol(name)) +
						    "}"
					   : "{\"ok\":false}";
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "vol") {
			std::string vs = param("v");
			bool ok = !vs.empty() &&
				  write_music_vol(name, atoi(vs.c_str()));
			std::string j =
				"{\"ok\":" + std::string(ok ? "true" : "false") +
				",\"vol\":" + std::to_string(read_music_vol(name)) +
				"}";
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "addlocal") {
			std::string n = add_local_music(param("p"), param("n"));
			std::string j = n.empty()
						? "{\"ok\":false}"
						: "{\"ok\":true,\"name\":\"" +
							  json_escape(n) + "\"}";
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "addurl") {
			std::string n = add_local_url(param("p"));
			std::string j = n.empty()
						? "{\"ok\":false}"
						: "{\"ok\":true,\"name\":\"" +
							  json_escape(n) + "\"}";
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "addfs") {
			std::string n = add_local_fs(param("n"));
			std::string j = n.empty()
						? "{\"ok\":false}"
						: "{\"ok\":true,\"name\":\"" +
							  json_escape(n) + "\"}";
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "lsdir") {
			std::string j = list_dir_json(param("p"));
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "localfile") {
			std::string p = local_path_of(name);
			std::string data;
			bool got = false;
			if (is_url_path(p))
				got = http_get(p, data, 200u * 1024u * 1024u);
			else if (!p.empty())
				got = read_any_file(p, data,
						    400u * 1024u * 1024u);
			if (got) {
				std::string ctname = p;
				size_t q = ctname.find('?');
				if (q != std::string::npos)
					ctname = ctname.substr(0, q);
				std::string ct = music_content_type(ctname);
				send_response(s, ct.c_str(), data.data(),
					      data.size());
			} else {
				send_response(s, "text/plain", "no music", 8,
					      404);
			}
		} else if (action == "export") {
			bool audio = param("audio") == "1";
			std::string j = music_json(audio);
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "pack") {
			std::string z = music_pack_zip();
			send_response(s, "application/zip", z.data(), z.size());
		} else if (action == "file") {
			std::string data;
			if (read_music_file(name, data)) {
				std::string ct = music_content_type(name);
				send_response(s, ct.c_str(), data.data(),
					      data.size());
			} else {
				send_response(s, "text/plain", "no music", 8,
					      404);
			}
		} else if (action == "play") {
			set_play_state("play", name);
			std::string j = play_state_json();
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "stop") {
			set_play_state("stop", "");
			std::string j = play_state_json();
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "list") {
			std::string j = list_music_json();
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "del") {
			bool ok = delete_music_file(name);
			std::string j = ok ? "{\"ok\":true}" : "{\"ok\":false}";
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else if (action == "rename") {
			bool ok = rename_music_file(name, param("to"));
			std::string j = ok ? "{\"ok\":true}" : "{\"ok\":false}";
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		} else {
			std::string j = play_state_json();
			send_response(s, "application/json; charset=utf-8",
				      j.data(), j.size());
		}
	} else if (path == "/api/pack") {
		std::string action = param("action");
		std::string j;
		if (method == "POST" && action == "stage") {
			bool ok = pack_stage_file(param("n"), body);
			j = ok ? "{\"ok\":true}" : "{\"ok\":false}";
		} else if (method == "POST" && action == "import") {
			j = pack_import(body);
		} else if (action == "clear") {
			pack_clear_stage();
			j = "{\"ok\":true}";
		} else {
			std::string z = music_pack_zip();
			send_response(s, "application/zip", z.data(), z.size());
			pack_clear_stage();
			return;
		}
		send_response(s, "application/json; charset=utf-8", j.data(),
			      j.size());
	} else if (path == "/api/thumb") {
		std::string scene = param("scene");
		thumb_req r;
		r.scene = scene;
		if (!scene.empty())
			run_graphics([&]() { capture_thumb_task(&r); });
		if (r.ok) {
			std::vector<unsigned char> bmp =
				rgba_to_bmp(r.rgba, THUMB_W, THUMB_H);
			send_response(s, "image/bmp", bmp.data(), bmp.size());
		} else {
			send_response(s, "text/plain", "no thumb", 8, 404);
		}
	} else {
		send_response(s, "text/plain", "not found", 9, 404);
	}
}

static std::atomic<bool> g_running{false};
static SOCKET g_listen = INVALID_SOCKET;
static std::thread g_server_thread;
static int g_port = DEFAULT_PORT;

static void server_loop()
{
	while (g_running) {
		fd_set rd;
		FD_ZERO(&rd);
		FD_SET(g_listen, &rd);
		timeval tv = {0, 300000};
		int sel = select(0, &rd, nullptr, nullptr, &tv);
		if (sel <= 0)
			continue;
		SOCKET c = accept(g_listen, nullptr, nullptr);
		if (c == INVALID_SOCKET)
			continue;
		DWORD tmo = 8000;
		setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo,
			   sizeof(tmo));
		setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tmo,
			   sizeof(tmo));
		handle_client(c);
		closesocket(c);
	}
}

static void log_urls()
{
	char host[256];
	if (gethostname(host, sizeof(host)) != 0)
		return;
	struct addrinfo hints = {};
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo *res = nullptr;
	if (getaddrinfo(host, nullptr, &hints, &res) != 0)
		return;
	for (struct addrinfo *p = res; p; p = p->ai_next) {
		char ip[64] = {};
		struct sockaddr_in *sa = (struct sockaddr_in *)p->ai_addr;
		if (inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip)) &&
		    strcmp(ip, "127.0.0.1") != 0)
			blog(LOG_INFO,
			     "[web-remote] 手机浏览器打开：http://%s:%d/", ip,
			     g_port);
	}
	freeaddrinfo(res);
	blog(LOG_INFO, "[web-remote] 本机打开：http://127.0.0.1:%d/", g_port);
}

/* 取本机第一个非回环 IPv4 地址作为遥控网址的主机 */
static std::string lan_ip()
{
	std::string out;
	char host[256];
	if (gethostname(host, sizeof(host)) != 0)
		return out;
	struct addrinfo hints = {};
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo *res = nullptr;
	if (getaddrinfo(host, nullptr, &hints, &res) != 0)
		return out;
	for (struct addrinfo *p = res; p; p = p->ai_next) {
		char ip[64] = {};
		struct sockaddr_in *sa = (struct sockaddr_in *)p->ai_addr;
		if (inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip)) &&
		    strcmp(ip, "127.0.0.1") != 0) {
			out = ip;
			break;
		}
	}
	freeaddrinfo(res);
	return out;
}

static std::string remote_url()
{
	std::string ip = lan_ip();
	if (ip.empty())
		ip = "127.0.0.1";
	return "http://" + ip + ":" + std::to_string(g_port) + "/";
}

/* ---------- 工具菜单项：一键打开 / 复制遥控网址 ---------- */
static void menu_open_page(void *private_data)
{
	UNUSED_PARAMETER(private_data);
	std::string url = remote_url();
	wchar_t wurl[512] = {};
	MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, wurl, 511);
	HINSTANCE r = ShellExecuteW(nullptr, L"open", wurl, nullptr, nullptr,
				    SW_SHOWNORMAL);
	blog(LOG_INFO, "[web-remote] 工具菜单：打开 %s (ret=%d)", url.c_str(),
	     (int)(intptr_t)r);
}

static void menu_copy_url(void *private_data)
{
	UNUSED_PARAMETER(private_data);
	std::string url = remote_url();
	wchar_t wurl[512] = {};
	int n = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, wurl, 511);
	if (n <= 1)
		return;
	if (!OpenClipboard(nullptr))
		return;
	EmptyClipboard();
	HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (size_t)n * sizeof(wchar_t));
	if (h) {
		void *dst = GlobalLock(h);
		if (dst) {
			memcpy(dst, wurl, (size_t)n * sizeof(wchar_t));
			GlobalUnlock(h);
			if (!SetClipboardData(CF_UNICODETEXT, h))
				GlobalFree(h);
		} else {
			GlobalFree(h);
		}
	}
	CloseClipboard();
	blog(LOG_INFO, "[web-remote] 工具菜单：已复制 %s", url.c_str());
}

static bool start_server()
{
	WSADATA wsa = {};
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
		blog(LOG_ERROR, "[web-remote] WSAStartup 失败");
		return false;
	}

	const char *env = getenv("OBS_WEB_REMOTE_PORT");
	if (env && atoi(env) > 0)
		g_port = atoi(env);

	g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (g_listen == INVALID_SOCKET) {
		blog(LOG_ERROR, "[web-remote] socket 创建失败");
		return false;
	}
	BOOL reuse = TRUE;
	setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse,
		   sizeof(reuse));

	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons((u_short)g_port);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(g_listen, (sockaddr *)&addr, sizeof(addr)) != 0) {
		blog(LOG_ERROR, "[web-remote] 端口 %d 被占用，无法监听", g_port);
		closesocket(g_listen);
		g_listen = INVALID_SOCKET;
		return false;
	}
	if (listen(g_listen, 16) != 0) {
		closesocket(g_listen);
		g_listen = INVALID_SOCKET;
		return false;
	}

	g_running = true;
	g_server_thread = std::thread(server_loop);
	blog(LOG_INFO, "[web-remote] HTTP 服务已启动，端口 %d", g_port);
	log_urls();
	return true;
}

static void stop_server()
{
	if (!g_running)
		return;
	g_running = false;
	if (g_server_thread.joinable())
		g_server_thread.join();
	if (g_listen != INVALID_SOCKET) {
		closesocket(g_listen);
		g_listen = INVALID_SOCKET;
	}
	WSACleanup();
	blog(LOG_INFO, "[web-remote] HTTP 服务已停止");
}

/* ============================ 模块注册 ============================ */

bool obs_module_load(void)
{
	start_server();

	/* 「工具」菜单里加两个按钮：打开遥控页面 / 复制网址 */
	obs_frontend_add_tools_menu_item(obs_module_text("Menu.OpenPage"),
					 menu_open_page, nullptr);
	obs_frontend_add_tools_menu_item(obs_module_text("Menu.CopyUrl"),
					 menu_copy_url, nullptr);
	blog(LOG_INFO, "[web-remote] 已添加「工具」菜单项：%s / %s",
	     obs_module_text("Menu.OpenPage"), obs_module_text("Menu.CopyUrl"));

	blog(LOG_INFO, "[web-remote] 网页远程控制插件已加载 (v%s)",
	     PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	stop_server();
	blog(LOG_INFO, "[web-remote] 插件已卸载");
}

