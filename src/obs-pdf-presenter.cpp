/*
 * obs-pdf-presenter —— OBS 原生「演示文稿播放器」插件
 * 在 OBS 来源列表直接出现「演示文稿播放器」，选择 PDF 文件即可播放，
 * 支持快捷键翻页、跳页、自动播放。PDF 用 PDFium 渲染。
 * PPT/PPTX 请先用 PowerPoint 另存为 PDF 后再加载。
 *
 * 本项目按 GNU GPL v2 协议开源。
 */
#include <obs-module.h>
#include <obs.h>
#include <obs-frontend-api.h>
#include <graphics/graphics.h>
#include <graphics/matrix4.h>
#include <graphics/vec2.h>

#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <thread>
#include <algorithm>
#include <cstring>
#include <cctype>
#include <cmath>
#include <cstdio>

#ifdef PDF_USE_QT
#include <QMainWindow>
#include <QWidget>
#include <QSlider>
#include <QLabel>
#include <QTimer>
#include <QPointer>
#include <QString>
#include <QPoint>
#endif

#define PLUGIN_NAME    "obs-pdf-presenter"
#define PLUGIN_VERSION "1.0.4"

/* 悬浮控制窗消息/控件 ID */
#define WM_CTRL_REFRESH (WM_USER + 10)
#define ID_CTRL_PREV 1001
#define ID_CTRL_NEXT 1002
#define ID_CTRL_CLOSE 1003
#define ID_CTRL_PLAY 1004
#define ID_CTRL_RESTART 1005

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "zh-CN")

/* ============================= 运行时定位的资源 ============================= */
static std::string g_module_dir;   // 插件 dll 所在目录（放 pdfium.dll）

/* ============================= PDFium 动态绑定 ============================= */
typedef void  *FPDF_DOCUMENT;
typedef void  *FPDF_PAGE;
typedef void  *FPDF_BITMAP;
typedef unsigned int FPDF_DWORD;
typedef const char   *FPC_BYTESTRING;

static HMODULE g_pdfium = nullptr;
static void (*pFPDF_InitLibrary)(void);
static FPDF_DOCUMENT (*pFPDF_LoadDocument)(FPC_BYTESTRING, FPC_BYTESTRING);
static int (*pFPDF_GetPageCount)(FPDF_DOCUMENT);
static FPDF_PAGE (*pFPDF_LoadPage)(FPDF_DOCUMENT, int);
static void (*pFPDF_ClosePage)(FPDF_PAGE);
static void (*pFPDF_CloseDocument)(FPDF_DOCUMENT);
static float (*pFPDF_GetPageWidth)(FPDF_PAGE);
static float (*pFPDF_GetPageHeight)(FPDF_PAGE);
static int (*pFPDF_GetPageSizeByIndex)(FPDF_DOCUMENT, int, double *, double *);
static FPDF_BITMAP (*pFPDFBitmap_Create)(int, int, int);
static void (*pFPDFBitmap_FillRect)(FPDF_BITMAP, int, int, int, int, FPDF_DWORD);
static void *(*pFPDFBitmap_GetBuffer)(FPDF_BITMAP);
static void (*pFPDFBitmap_Destroy)(FPDF_BITMAP);
static void (*pFPDF_RenderPageBitmap)(FPDF_BITMAP, FPDF_PAGE, int, int, int,
				      int, int, int);
static void (*pFPDF_DestroyLibrary)(void);

static bool pdfium_ok()
{
	return g_pdfium && pFPDF_InitLibrary && pFPDF_LoadDocument &&
	       pFPDF_GetPageCount && pFPDF_LoadPage && pFPDF_ClosePage &&
	       pFPDF_CloseDocument && pFPDF_GetPageWidth && pFPDF_GetPageHeight &&
	       pFPDF_GetPageSizeByIndex &&
	       pFPDFBitmap_Create && pFPDFBitmap_FillRect && pFPDFBitmap_GetBuffer &&
	       pFPDFBitmap_Destroy && pFPDF_RenderPageBitmap;
}

/* ============================= 工具函数 ============================= */
static std::wstring utf8_to_wide(const std::string &utf8)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
	if (n <= 0)
		return L"";
	std::wstring w(n, 0);
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], n);
	return w;
}

static std::string wide_to_utf8(const std::wstring &w)
{
	int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0,
				    nullptr, nullptr);
	if (n <= 0)
		return "";
	std::string s(n, 0);
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
	return s;
}

static void load_pdfium()
{
	if (g_pdfium)
		return;
	std::string dll = g_module_dir + "\\pdfium.dll";
	g_pdfium = LoadLibraryW(utf8_to_wide(dll).c_str());
	if (!g_pdfium) {
		blog(LOG_WARNING, "[pdf-presenter] 未找到 pdfium.dll，PDF/PPT 无法渲染");
		return;
	}
#define LOAD_PFN(name, sym)                                                    \
	do {                                                                   \
		*(void **)&(sym) = (void *)GetProcAddress(g_pdfium, name);    \
	} while (0)
	LOAD_PFN("FPDF_InitLibrary", pFPDF_InitLibrary);
	LOAD_PFN("FPDF_LoadDocument", pFPDF_LoadDocument);
	LOAD_PFN("FPDF_GetPageCount", pFPDF_GetPageCount);
	LOAD_PFN("FPDF_LoadPage", pFPDF_LoadPage);
	LOAD_PFN("FPDF_ClosePage", pFPDF_ClosePage);
	LOAD_PFN("FPDF_CloseDocument", pFPDF_CloseDocument);
	LOAD_PFN("FPDF_GetPageWidth", pFPDF_GetPageWidth);
	LOAD_PFN("FPDF_GetPageHeight", pFPDF_GetPageHeight);
	LOAD_PFN("FPDF_GetPageSizeByIndex", pFPDF_GetPageSizeByIndex);
	LOAD_PFN("FPDFBitmap_Create", pFPDFBitmap_Create);
	LOAD_PFN("FPDFBitmap_FillRect", pFPDFBitmap_FillRect);
	LOAD_PFN("FPDFBitmap_GetBuffer", pFPDFBitmap_GetBuffer);
	LOAD_PFN("FPDFBitmap_Destroy", pFPDFBitmap_Destroy);
	LOAD_PFN("FPDF_RenderPageBitmap", pFPDF_RenderPageBitmap);
	LOAD_PFN("FPDF_DestroyLibrary", pFPDF_DestroyLibrary);
#undef LOAD_PFN
	if (pdfium_ok())
		pFPDF_InitLibrary();
}

/* ============================= 源结构 ============================= */

static std::string lowercase(const std::string &s)
{
	std::string r = s;
	std::transform(r.begin(), r.end(), r.begin(),
		       [](unsigned char c) { return (char)std::tolower(c); });
	return r;
}

/* 取扩展名（小写，不含点） */
static std::string get_ext(const std::string &path)
{
	size_t p = path.find_last_of('.');
	if (p == std::string::npos)
		return "";
	return lowercase(path.substr(p + 1));
}

/* 把路径里的 '/' 统一成 '\\'，避免 PowerShell / PowerPoint 无法解析 */
static std::string normalize_path(std::string s)
{
	for (auto &c : s)
		if (c == '/')
			c = '\\';
	return s;
}

/* 文件是否存在 */
static bool file_exists(const std::wstring &path)
{
	return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

/* ============================= 源结构 ============================= */
#define CANVAS_W 1920
#define CANVAS_H 1080

struct pdf_source;

/* 悬浮控制窗（独立线程、始终置顶）：显示页数 + 上一页/下一页按钮 */
struct ctrl_window {
	HWND hwnd = nullptr;
	HWND label = nullptr;
	HWND playBtn = nullptr;
	std::thread thd;
	pdf_source *src = nullptr;
	bool active = false;
	int page = 0;
	int total = 0;
};

struct pdf_source {
	obs_source_t *source;
	obs_data_t *settings;

	std::string srcFile;   // 用户选择的原始文件
	std::string pdfPath;   // 实际被渲染的 pdf（PPT 转换后）
	FPDF_DOCUMENT doc = nullptr;
	int pageCount = 0;
	int curPage = 0;

	gs_texture_t *tex = nullptr;
	int texW = 0, texH = 0;              // 纹理当前尺寸（渲染线程管理）
	int canvasW = CANVAS_W, canvasH = CANVAS_H; // 画布实际尺寸（随 PDF 页面比例）
	std::vector<uint8_t> canvas;         // canvasW x canvasH BGRA
	bool canvasDirty = false;            // 画布已更新，等待渲染线程上传纹理

	ctrl_window *cw = nullptr;           // 悬浮控制窗（可空）

	bool autoplay = false;
	int interval = 5;
	float acc = 0;   // 自动播放计时（秒）
	bool reset_on_scene = false; // 切换场景时自动回到第 1 页
};

/* 活动中的演示文稿源（用于「切换场景自动回第 1 页」） */
static std::mutex g_src_mutex;
static std::vector<struct pdf_source *> g_live_sources;
/* 插件已卸载标记：卸载后 libobs 仍可能在任务线程上延迟销毁来源，
 * 那时不能再调用 pdfium（库已卸载会 c0000005）。 */
static std::atomic<bool> g_pdfium_shutdown{false};

#ifdef PDF_USE_QT
/* 供原生控制条上显示页码用（只存数值，避免持有源指针造成野指针） */
static struct pdf_source *g_overlay_src = nullptr;
static volatile int g_overlay_cur = 0;
static volatile int g_overlay_total = 0;

/* 每次翻页/载入后调用，刷新页码数值 */
static inline void overlay_note_pages(struct pdf_source *s)
{
	if (!s)
		return;
	g_overlay_cur = s->curPage;
	g_overlay_total = s->pageCount;
}
#endif

static const char *get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("Name");
}

static void render_page(struct pdf_source *s, int page)
{
	if (!s->doc || page < 1 || page > s->pageCount)
		return;

	/* 用 GetPageSizeByIndex 取页面尺寸（double 出参，稳定可靠） */
	double pw = 0, ph = 0;
	if (!pFPDF_GetPageSizeByIndex(s->doc, page - 1, &pw, &ph)) {
		blog(LOG_WARNING, "[pdf-presenter] GetPageSizeByIndex 失败 (page %d)", page);
		return;
	}
	if (pw <= 0 || ph <= 0) {
		blog(LOG_WARNING, "[pdf-presenter] 页面尺寸无效 (page %d): %.1fx%.1f", page,
		     pw, ph);
		return;
	}

	FPDF_PAGE pg = pFPDF_LoadPage(s->doc, page - 1);
	if (!pg) {
		blog(LOG_WARNING, "[pdf-presenter] LoadPage 失败 (page %d)", page);
		return;
	}

	/* 以 1920x1080 为上限等比缩放页面，画布 = 页面实际渲染尺寸 */
	float fit = std::min((float)CANVAS_W / (float)pw, (float)CANVAS_H / (float)ph);
	int dw = (int)std::lround(pw * fit);
	int dh = (int)std::lround(ph * fit);
	if (dw < 1)
		dw = 1;
	if (dh < 1)
		dh = 1;

	FPDF_BITMAP bmp = pFPDFBitmap_Create(dw, dh, 1);
	if (!bmp) {
		blog(LOG_WARNING, "[pdf-presenter] FPDFBitmap_Create 失败 (%dx%d)", dw, dh);
		pFPDF_ClosePage(pg);
		return;
	}
	pFPDFBitmap_FillRect(bmp, 0, 0, dw, dh, 0xFFFFFFFF);
	pFPDF_RenderPageBitmap(bmp, pg, 0, 0, dw, dh, 0, 0);
	const uint8_t *src = (const uint8_t *)pFPDFBitmap_GetBuffer(bmp);
	if (!src) {
		blog(LOG_WARNING, "[pdf-presenter] Bitmap_GetBuffer 失败");
		pFPDFBitmap_Destroy(bmp);
		pFPDF_ClosePage(pg);
		return;
	}

	/* 画布 = 页面渲染尺寸（BGRA），直接拷贝，不强制 1920x1080 */
	s->canvas.resize((size_t)dw * dh * 4);
	memcpy(s->canvas.data(), src, (size_t)dw * dh * 4);
	s->canvasW = dw;
	s->canvasH = dh;

	pFPDFBitmap_Destroy(bmp);
	pFPDF_ClosePage(pg);

	/* 只更新 CPU 画布，纹理在 video_render（渲染线程）里上传 */
	s->canvasDirty = true;

	/* 若控制窗打开，刷新页数显示 */
	if (s->cw && s->cw->hwnd)
		PostMessageW(s->cw->hwnd, WM_CTRL_REFRESH,
			     (WPARAM)(intptr_t)page,
			     (LPARAM)(intptr_t)s->pageCount);

	blog(LOG_INFO, "[pdf-presenter] 已渲染第 %d/%d 页 (%.1fx%.1f -> %dx%d)", page,
	     s->pageCount, pw, ph, dw, dh);
}

static void open_ctrl_window(struct pdf_source *s);

static void load_document(struct pdf_source *s)
{
	if (s->doc) {
		pFPDF_CloseDocument(s->doc);
		s->doc = nullptr;
	}
	s->pageCount = 0;
	s->pdfPath.clear();
	if (s->srcFile.empty())
		return;
	if (!pdfium_ok())
		return;

	std::string path = s->srcFile;
	std::string ext = get_ext(path);
	if (ext == "ppt" || ext == "pptx") {
		/* 按用户要求：插件只直接播放 PDF，PPTX 请先转为 PDF 再加载 */
		blog(LOG_INFO,
		     "[pdf-presenter] 检测到 PPT/PPTX。本插件只直接播放 PDF，请先用 PowerPoint 将该文件另存为 PDF 再加载。");
		return;
	}
	s->pdfPath = path;
	s->doc = pFPDF_LoadDocument(path.c_str(), nullptr);
	if (!s->doc) {
		blog(LOG_WARNING, "[pdf-presenter] 无法打开文档: %s", path.c_str());
		return;
	}
	s->pageCount = pFPDF_GetPageCount(s->doc);
	blog(LOG_INFO, "[pdf-presenter] 已载入 %s（%d 页）", path.c_str(),
	     s->pageCount);

	/* 载入成功后自动弹出页数/翻页控制窗（用户可自行关闭） */
#ifdef PDF_USE_QT
	g_overlay_src = s;
	overlay_note_pages(s);
#else
	if (s->pageCount > 0 && !s->cw)
		open_ctrl_window(s);
#endif
}

/* 翻页并应用（改设置后触发 update 统一重渲染） */
static void advance(struct pdf_source *s, int delta)
{
	int page = (int)obs_data_get_int(s->settings, "page") + delta;
	if (page < 1)
		page = 1;
	if (s->pageCount > 0 && page > s->pageCount)
		page = s->pageCount;
	obs_data_set_int(s->settings, "page", page);
	obs_source_update(s->source, s->settings);
}

/* 自动播放：libobs 每帧回调（不用依赖前端 API 的 obs_timer_*） */
static void video_tick(void *data, float seconds)
{
	struct pdf_source *s = (struct pdf_source *)data;
#ifdef PDF_USE_QT
	if (g_overlay_src == s)
		overlay_note_pages(s);
#endif
	if (!s->autoplay || s->pageCount <= 0)
		return;
	s->acc += seconds;
	if (s->acc >= (float)s->interval) {
		s->acc = 0;
		advance(s, 1);
	}
}

static void toggle_autoplay(struct pdf_source *s);
static void restart_playback(struct pdf_source *s);

/* ---------- 判断某个来源是否在当前输出场景里（含一层群组） ----------
 * 用户要求：翻页只作用于当前场景里的演示文稿，不能顺带翻别的场景。 */
struct find_ctx {
	obs_source_t *target;
	bool found;
};

static bool find_item_cb(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	UNUSED_PARAMETER(scene);
	struct find_ctx *c = (struct find_ctx *)param;
	obs_source_t *s = obs_sceneitem_get_source(item);
	if (!s)
		return true;
	if (s == c->target) {
		c->found = true;
		return false;
	}
	if (obs_source_get_type(s) == OBS_SOURCE_TYPE_SCENE) {
		obs_scene_t *inner = obs_scene_from_source(s);
		if (inner) {
			struct find_ctx sub = {c->target, false};
			obs_scene_enum_items(inner, find_item_cb, &sub);
			if (sub.found) {
				c->found = true;
				return false;
			}
		}
	}
	return true;
}

static bool source_in_current_scene(obs_source_t *src)
{
	if (!src)
		return false;
	obs_source_t *cur = obs_frontend_get_current_scene();
	if (!cur)
		return false;
	bool found = false;
	obs_scene_t *scene = obs_scene_from_source(cur);
	if (scene) {
		struct find_ctx c = {src, false};
		obs_scene_enum_items(scene, find_item_cb, &c);
		found = c.found;
	}
	obs_source_release(cur);
	return found;
}

static void hotkey_next(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey,
			bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	struct pdf_source *s = (struct pdf_source *)data;
	if (pressed && source_in_current_scene(s->source))
		advance(s, 1);
}

static void hotkey_prev(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey,
			bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	struct pdf_source *s = (struct pdf_source *)data;
	if (pressed && source_in_current_scene(s->source))
		advance(s, -1);
}

/* ---------- 显示 / 隐藏：切换本来源在所有场景里的可见性 ---------- */
struct vis_job {
	obs_source_t *src;
	bool visible;
};

static void vis_task(void *param)
{
	struct vis_job *j = (struct vis_job *)param;
	if (j->src) {
		const char *name = obs_source_get_name(j->src);
		obs_frontend_source_list list = {};
		obs_frontend_get_scenes(&list);
		for (size_t i = 0; i < list.sources.num; i++) {
			obs_scene_t *scene =
				obs_scene_from_source(list.sources.array[i]);
			if (!scene || !name)
				continue;
			obs_sceneitem_t *item =
				obs_scene_find_source(scene, name);
			if (item)
				obs_sceneitem_set_visible(item, j->visible);
		}
		obs_frontend_source_list_free(&list);
		obs_source_release(j->src);
	}
	delete j;
}

static void queue_visibility(struct pdf_source *s, bool visible)
{
	if (!s->source)
		return;
	struct vis_job *j = new struct vis_job();
	j->src = obs_source_get_ref(s->source);
	j->visible = visible;
	if (!j->src) {
		delete j;
		return;
	}
	obs_queue_task(OBS_TASK_GRAPHICS, vis_task, j, false);
}

static void hotkey_show(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey,
			bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		queue_visibility((struct pdf_source *)data, true);
}

static void hotkey_hide(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey,
			bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		queue_visibility((struct pdf_source *)data, false);
}

/* 重新播放：回到第 1 页并从头自动播放 */
static void hotkey_restart(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey,
			   bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	restart_playback((struct pdf_source *)data);
}

static bool prev_btn(obs_properties_t *props, obs_property_t *prop, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(prop);
	advance((struct pdf_source *)data, -1);
	return false; // 保持属性窗口打开，方便连点
}

/* ============================= 悬浮控制窗 ============================= */
struct advance_job {
	struct pdf_source *s;
	int delta;
};
static void advance_job_run(void *param)
{
	struct advance_job *j = (struct advance_job *)param;
	advance(j->s, j->delta);
	delete j;
}
/* 从控制窗线程安全地把翻页调度到 OBS UI 线程 */
static void advance_on_ui(struct pdf_source *s, int delta)
{
	struct advance_job *j = new struct advance_job{s, delta};
	obs_queue_task(OBS_TASK_UI, advance_job_run, j, false);
}

/* 播放类动作：从控制窗线程调度到 OBS UI 线程执行 */
struct action_job {
	struct pdf_source *s;
	int what; /* 0=播放/暂停切换  1=重新播放 */
};
static void action_job_run(void *param)
{
	struct action_job *j = (struct action_job *)param;
	if (j->what == 0)
		toggle_autoplay(j->s);
	else
		restart_playback(j->s);
	delete j;
}
static void action_on_ui(struct pdf_source *s, int what)
{
	struct action_job *j = new struct action_job{s, what};
	obs_queue_task(OBS_TASK_UI, action_job_run, j, false);
}

static LRESULT CALLBACK ctrl_wndproc(HWND hwnd, UINT msg, WPARAM wParam,
				     LPARAM lParam)
{
	struct ctrl_window *cw =
		(struct ctrl_window *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
	switch (msg) {
	case WM_COMMAND:
		switch (LOWORD(wParam)) {
		case ID_CTRL_PREV:
			if (cw)
				advance_on_ui(cw->src, -1);
			return 0;
		case ID_CTRL_NEXT:
			if (cw)
				advance_on_ui(cw->src, 1);
			return 0;
		case ID_CTRL_PLAY:
			if (cw)
				action_on_ui(cw->src, 0);
			return 0;
		case ID_CTRL_RESTART:
			if (cw)
				action_on_ui(cw->src, 1);
			return 0;
		case ID_CTRL_CLOSE:
			if (cw)
				cw->active = false;
			PostMessageW(hwnd, WM_CLOSE, 0, 0);
			return 0;
		}
		break;
	case WM_CTRL_REFRESH:
		if (cw) {
			cw->page = (int)(intptr_t)wParam;
			cw->total = (int)(intptr_t)lParam;
			if (cw->label) {
				char tmp[64];
				snprintf(tmp, sizeof(tmp), "第 %d 页 / 共 %d 页",
					 cw->page, cw->total);
				SetWindowTextW(cw->label, utf8_to_wide(tmp).c_str());
			}
			if (cw->playBtn && cw->src)
				SetWindowTextW(cw->playBtn,
					       cw->src->autoplay ? L"暂停" : L"播放");
		}
		return 0;
	case WM_LBUTTONDOWN: /* 整条可拖动 */
		ReleaseCapture();
		SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
		return 0;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void ctrl_window_run(struct pdf_source *s)
{
	struct ctrl_window *cw = s->cw;
	if (!cw)
		return;
	HINSTANCE inst = GetModuleHandleW(nullptr);
	const wchar_t *cls = L"ObsPdfPresenterCtrlWnd";
	WNDCLASSEXW wc = {};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = ctrl_wndproc;
	wc.hInstance = inst;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = cls;
	RegisterClassExW(&wc);

	std::wstring title = utf8_to_wide("演示文稿控制 - ");
	const char *nm = obs_source_get_name(s->source);
	title += utf8_to_wide(nm ? nm : "");

	/* 按系统 DPI 缩放，避免高分屏上控制条小到看不清 */
	int dpi = 96;
	HDC screen = GetDC(nullptr);
	if (screen) {
		dpi = GetDeviceCaps(screen, LOGPIXELSX);
		ReleaseDC(nullptr, screen);
	}
	if (dpi <= 0)
		dpi = 96;
	auto S = [dpi](int v) { return MulDiv(v, dpi, 96); };

	int W = S(460), H = S(52);
	int sw = GetSystemMetrics(SM_CXSCREEN);
	int sh = GetSystemMetrics(SM_CYSCREEN);
	int px = sw / 2 - W / 2;
	int py = sh - H - S(120); /* 屏幕下方居中，避开任务栏 */
	if (px < S(20))
		px = S(20);
	if (py < S(20))
		py = S(20);

	DWORD exstyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
	HWND hwnd = CreateWindowExW(exstyle, cls, title.c_str(),
				    WS_POPUP | WS_VISIBLE, px, py, W, H, nullptr,
				    nullptr, inst, nullptr);
	if (!hwnd)
		return;
	SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cw);
	cw->hwnd = hwnd;

	HFONT font = CreateFontW(-S(22), 0, 0, 0, FW_BOLD, 0, 0, 0,
				 DEFAULT_CHARSET, 0, 0, 0, 0, L"Microsoft YaHei UI");
	HWND prev = CreateWindowExW(
		0, L"BUTTON", L"<", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
		S(2), S(2), S(46), S(48), hwnd, (HMENU)ID_CTRL_PREV, inst,
		nullptr);
	HWND label = CreateWindowExW(0, L"STATIC", L"第 0 页 / 共 0 页",
				     WS_CHILD | WS_VISIBLE | SS_CENTER |
					     SS_CENTERIMAGE,
				     S(50), S(2), S(200), S(48), hwnd, nullptr, inst,
				     nullptr);
	HWND next = CreateWindowExW(
		0, L"BUTTON", L">", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
		S(252), S(2), S(46), S(48), hwnd, (HMENU)ID_CTRL_NEXT, inst,
		nullptr);
	HWND play = CreateWindowExW(0, L"BUTTON", L"播放",
				    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
				    S(302), S(2), S(60), S(48), hwnd,
				    (HMENU)ID_CTRL_PLAY, inst, nullptr);
	HWND restart = CreateWindowExW(0, L"BUTTON", L"重播",
				       WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
				       S(366), S(2), S(62), S(48), hwnd,
				       (HMENU)ID_CTRL_RESTART, inst, nullptr);
	HWND close = CreateWindowExW(0, L"BUTTON", L"x",
				     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
				     S(432), S(2), S(24), S(48), hwnd,
				     (HMENU)ID_CTRL_CLOSE, inst, nullptr);
	SendMessageW(prev, WM_SETFONT, (WPARAM)font, TRUE);
	SendMessageW(label, WM_SETFONT, (WPARAM)font, TRUE);
	SendMessageW(next, WM_SETFONT, (WPARAM)font, TRUE);
	SendMessageW(play, WM_SETFONT, (WPARAM)font, TRUE);
	SendMessageW(restart, WM_SETFONT, (WPARAM)font, TRUE);
	SendMessageW(close, WM_SETFONT, (WPARAM)font, TRUE);
	cw->label = label;
	cw->playBtn = play;

	PostMessageW(hwnd, WM_CTRL_REFRESH, (WPARAM)(intptr_t)s->curPage,
		     (LPARAM)(intptr_t)s->pageCount);

	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0)) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	cw->hwnd = nullptr;
}

static void open_ctrl_window(struct pdf_source *s)
{
	if (s->cw || s->pageCount <= 0)
		return;
	struct ctrl_window *cw = new struct ctrl_window();
	cw->active = true;
	cw->src = s;
	s->cw = cw;
	cw->thd = std::thread([s]() { ctrl_window_run(s); });
}

static void close_ctrl_window(struct pdf_source *s)
{
	struct ctrl_window *cw = s->cw;
	if (!cw)
		return;
	cw->active = false;
	if (cw->hwnd)
		PostMessageW(cw->hwnd, WM_CLOSE, 0, 0);
	if (cw->thd.joinable())
		cw->thd.join();
	s->cw = nullptr;
	delete cw;
}

static bool ctrl_btn(obs_properties_t *props, obs_property_t *prop, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(prop);
	struct pdf_source *s = (struct pdf_source *)data;
	if (s->cw)
		close_ctrl_window(s);
	else
		open_ctrl_window(s);
	return true; // 刷新属性，更新按钮文字
}

/* ============ 播放控制（由悬浮控制窗调用） ============
 * 说明：按用户要求不再提供 OBS 原生媒体控制条（进度条没意义），
 * 页数信息与播放/暂停、重播全部放在悬浮控制窗里显示。 */
static void toggle_autoplay(struct pdf_source *s)
{
	/* 走 libobs 的媒体接口：会同步触发 media_play/media_pause 信号，
	 * OBS 原生控制条上的播放/暂停图标才会跟着变。 */
	obs_source_media_play_pause(s->source, s->autoplay);
}

static void restart_playback(struct pdf_source *s)
{
	/* 走 obs_source_media_restart 让原生控制条同步状态。
	 * 注意：重播只回第 1 页，不再强制打开自动播放（避免"莫名其妙自己翻页"）。 */
	obs_source_media_restart(s->source);
}

/* ============ OBS「可控制媒体源」接口 ============
 * 用户要求：保留画布上那条原生控制菜单（播放/暂停、重播、上一页/下一页），
 * 但不要进度条、要显示"第几页 / 共多少页"。
 * 做法：duration 恒返回 0 → OBS 把进度滑杆置灰不可拖动（等于没有进度条），
 * 控制菜单里的按钮照常可用；页码显示由悬浮控制窗给出。 */
static void media_play_pause(void *data, bool pause)
{
	struct pdf_source *s = (struct pdf_source *)data;
	if (s->autoplay == !pause)
		return;
	s->autoplay = !pause;
	s->acc = 0;
	obs_data_set_bool(s->settings, "autoplay", s->autoplay);
	obs_source_update(s->source, s->settings);
}

static void media_restart(void *data)
{
	struct pdf_source *s = (struct pdf_source *)data;
	s->acc = 0;
	obs_data_set_int(s->settings, "page", 1);
	/* 回到第 1 页但保持当前的播放/暂停状态：默认不自动播放 */
	obs_source_update(s->source, s->settings);
}

static void media_stop(void *data)
{
	struct pdf_source *s = (struct pdf_source *)data;
	s->autoplay = false;
	s->acc = 0;
	obs_data_set_bool(s->settings, "autoplay", false);
	obs_data_set_int(s->settings, "page", 1);
	obs_source_update(s->source, s->settings);
}

static void media_next(void *data)
{
	advance((struct pdf_source *)data, 1);
}

static void media_previous(void *data)
{
	advance((struct pdf_source *)data, -1);
}

static int64_t media_get_duration(void *data)
{
	UNUSED_PARAMETER(data);
	return 0; /* 0 = 不可定位，OBS 自动把进度滑杆置灰 */
}

static int64_t media_get_time(void *data)
{
	UNUSED_PARAMETER(data);
	return 0;
}

static void media_set_time(void *data, int64_t miliseconds)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(miliseconds);
}

static enum obs_media_state media_get_state(void *data)
{
	struct pdf_source *s = (struct pdf_source *)data;
	if (!s->doc || s->pageCount <= 0)
		return OBS_MEDIA_STATE_STOPPED;
	return s->autoplay ? OBS_MEDIA_STATE_PLAYING : OBS_MEDIA_STATE_PAUSED;
}

static bool next_btn(obs_properties_t *props, obs_property_t *prop, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(prop);
	advance((struct pdf_source *)data, 1);
	return false;
}

static void update(void *data, obs_data_t *settings)
{
	struct pdf_source *s = (struct pdf_source *)data;
	s->autoplay = obs_data_get_bool(settings, "autoplay");
	s->interval = (int)obs_data_get_int(settings, "interval");
	s->reset_on_scene = obs_data_get_bool(settings, "reset_on_scene");
	if (s->interval < 1)
		s->interval = 1;

	const char *f = obs_data_get_string(settings, "file");
	std::string nf = f ? normalize_path(f) : "";
	if (nf != s->srcFile) {
		s->srcFile = nf;
		load_document(s);
		s->curPage = 0;
		s->acc = 0;
	}

	if (!s->srcFile.empty() && s->doc) {
		int target = (int)obs_data_get_int(settings, "page");
		if (target < 1)
			target = 1;
		if (s->pageCount > 0 && target > s->pageCount)
			target = s->pageCount;
		if (target != s->curPage) {
			s->curPage = target;
			render_page(s, target);
		}
	}
}

static void video_render(void *data, gs_effect_t *effect_unused)
{
	UNUSED_PARAMETER(effect_unused);
	struct pdf_source *s = (struct pdf_source *)data;
	if (s->canvas.empty())
		return;

	/* 纹理创建/上传必须在渲染线程内进行，画布尺寸变化时重建纹理 */
	if (!s->tex || s->texW != s->canvasW || s->texH != s->canvasH) {
		if (s->tex) {
			gs_texture_destroy(s->tex);
			s->tex = nullptr;
		}
		s->tex = gs_texture_create(s->canvasW, s->canvasH, GS_BGRA, 1, nullptr,
					   GS_DYNAMIC);
		s->texW = s->canvasW;
		s->texH = s->canvasH;
	}
	if (s->tex && s->canvasDirty) {
		gs_texture_set_image(s->tex, s->canvas.data(), s->canvasW * 4, false);
		s->canvasDirty = false;
	}
	if (!s->tex)
		return;

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_technique_t *tech = gs_effect_get_technique(effect, "Draw");
	gs_technique_begin(tech);
	gs_technique_begin_pass(tech, 0);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), s->tex);

	/* 直接按当前矩阵绘制（含 OBS 的位置/缩放/旋转变换），不重置矩阵 */
	gs_draw_sprite(s->tex, 0, 0, 0);

	gs_technique_end_pass(tech);
	gs_technique_end(tech);
}

static uint32_t get_width(void *data)
{
	struct pdf_source *s = (struct pdf_source *)data;
	return s->canvasW;
}

static uint32_t get_height(void *data)
{
	struct pdf_source *s = (struct pdf_source *)data;
	return s->canvasH;
}

static obs_properties_t *get_properties(void *data)
{
	struct pdf_source *s = (struct pdf_source *)data;
	obs_properties_t *props = obs_properties_create();
	/* 页码信息（只读）：属性面板顶部直接显示"第几页 / 共多少页" */
	if (s) {
		char info[128];
		snprintf(info, sizeof(info), "当前第 %d 页 / 共 %d 页",
			 s->curPage > 0 ? s->curPage : 1,
			 s->pageCount > 0 ? s->pageCount : 0);
		obs_properties_add_text(props, "pageinfo", info, OBS_TEXT_INFO);
	}
	obs_properties_add_path(props, "file", obs_module_text("File"),
				OBS_PATH_FILE, "PDF (*.pdf)", nullptr);
	obs_properties_add_int(props, "page", obs_module_text("Page"), 1, 100000, 1);
	obs_properties_add_button(props, "prev", obs_module_text("Prev"), prev_btn);
	obs_properties_add_button(props, "next", obs_module_text("Next"), next_btn);
	obs_properties_add_button(
		props, "ctrl",
		(s->cw ? obs_module_text("CloseControl")
			: obs_module_text("OpenControl")),
		ctrl_btn);
	obs_properties_add_bool(props, "autoplay", obs_module_text("Autoplay"));
	obs_properties_add_int(props, "interval", obs_module_text("Interval"), 1,
				3600, 1);
	obs_properties_add_bool(props, "reset_on_scene",
				obs_module_text("ResetOnScene"));
	UNUSED_PARAMETER(s);
	return props;
}

static void get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "file", "");
	obs_data_set_default_int(settings, "page", 1);
	obs_data_set_default_bool(settings, "autoplay", false);
	obs_data_set_default_int(settings, "interval", 5);
	obs_data_set_default_bool(settings, "reset_on_scene", false);
}

/* ============ 用页码盖掉 OBS 原生控制条里的进度条（Qt 层） ============
 * OBS 媒体控制条的布局写死在 Qt 里，Win32 层面改不了；这里在运行时找到那根
 * 横向 QSlider，用尺寸相同的 QLabel 盖上去显示「第 X 页 / 共 Y 页」。
 * 没选中演示文稿源时控制条本身是隐藏的，标签也一起隐藏。 */
#ifdef PDF_USE_QT
static QPointer<QWidget> g_mw;      /* 主窗口（销毁后自动置空） */
static QPointer<QLabel> g_page_label;
static QPointer<QTimer> g_page_timer;
static bool g_overlay_logged = false;
static bool g_overlay_stopped = false;

/* 形如 00:00:00 / -00:00:00 的文本 */
static bool looks_like_time(const QString &t)
{
	int digits = 0, colons = 0;
	for (const QChar c : t) {
		if (c.isDigit())
			digits++;
		else if (c == QLatin1Char(':'))
			colons++;
	}
	return colons >= 2 && digits >= 6 && t.contains(QLatin1Char('/'));
}

static void start_page_overlay();

/* 找 OBS 媒体控制条（MediaControls）里那根进度滑杆 */
static QSlider *find_media_slider(QWidget *mw)
{
	const QList<QSlider *> sliders = mw->findChildren<QSlider *>();
	/* 1) 首选：父容器类名就是 MediaControls */
	for (QSlider *s : sliders) {
		if (!s->isVisible())
			continue;
		QWidget *par = s->parentWidget();
		if (!par)
			continue;
		if (strcmp(par->metaObject()->className(),
			   "MediaControls") == 0)
			return s;
	}
	/* 2) 兜底：与左端时间标签同一行且横向的滑杆 */
	QLabel *timeLbl = nullptr;
	for (QLabel *l : mw->findChildren<QLabel *>()) {
		if (l->isVisible() && looks_like_time(l->text())) {
			timeLbl = l;
			break;
		}
	}
	if (!timeLbl)
		return nullptr;
	const QPoint tc = timeLbl->mapTo(mw, timeLbl->rect().center());
	for (QSlider *s : sliders) {
		if (!s->isVisible() || s->width() < s->height() * 2 ||
		    s->width() < 40)
			continue;
		const QPoint c = s->mapTo(mw, s->rect().center());
		if (qAbs(c.y() - tc.y()) <= 20)
			return s;
	}
	return nullptr;
}

static void update_page_overlay()
{
	if (g_overlay_stopped)
		return;
	if (g_page_timer.isNull())
		start_page_overlay();
	if (g_mw.isNull()) /* 主窗口已销毁：绝不访问 */
		return;
	QWidget *mw = g_mw.data();

	QSlider *sl = find_media_slider(mw);
	if (!sl) {
		if (!g_page_label.isNull())
			g_page_label->hide();
		return;
	}

	/* 标签挂在主窗口上，不跟着滑杆一起被销毁 */
	if (g_page_label.isNull()) {
		g_page_label = new QLabel(mw);
		g_page_label->setAlignment(Qt::AlignCenter);
		g_page_label->setStyleSheet(
			"background:#232323;color:#eaeaea;"
			"font-family:'Microsoft YaHei UI';"
			"font-size:11px;font-weight:600;");
	}
	QLabel *lbl = g_page_label.data();
	QRect g = sl->geometry();
	g.moveTopLeft(sl->mapTo(mw, QPoint(0, 0)));
	lbl->setGeometry(g);

	if (g_overlay_total > 0) {
		const int cur = g_overlay_cur > 0 ? g_overlay_cur : 1;
		lbl->setText(QStringLiteral("第%1页/共%2页").arg(cur).arg(
			(int)g_overlay_total));
		lbl->show();
		lbl->raise();
		if (!g_overlay_logged) {
			g_overlay_logged = true;
			blog(LOG_INFO,
			     "[pdf-presenter] 已用页码标签覆盖原生进度条（%dx%d）",
			     sl->width(), sl->height());
		}
	} else {
		lbl->hide();
	}
}

static void start_page_overlay()
{
	if (g_overlay_stopped || !g_page_timer.isNull())
		return;
	void *mwin = obs_frontend_get_main_window();
	if (!mwin)
		return;
	g_mw = (QWidget *)mwin;
	g_page_timer = new QTimer(g_mw.data());
	QObject::connect(g_page_timer.data(), &QTimer::timeout,
			 []() { update_page_overlay(); });
	g_page_timer->start(400);
	update_page_overlay();
}

/* OBS 退出时立刻收摊，避免在窗口析构过程中再去 reparent/绘制 */
static void stop_page_overlay()
{
	g_overlay_stopped = true;
	if (!g_page_timer.isNull()) {
		g_page_timer->stop();
		QObject::disconnect(g_page_timer.data(), nullptr, nullptr,
				    nullptr);
		delete g_page_timer.data();
		g_page_timer = nullptr;
	}
	if (!g_page_label.isNull()) {
		delete g_page_label.data();
		g_page_label = nullptr;
	}
	g_overlay_logged = false;
}
#endif

/* ============ 切换场景自动回到第 1 页 ============
 * 勾选了「切换场景时自动回到第 1 页」的演示文稿源，在前端场景切换后
 * 会重置到第 1 页（保持原来的播放/暂停状态，不会自己开始播放）。 */
static void scene_reset_all(void)
{
	std::vector<struct pdf_source *> list;
	{
		std::lock_guard<std::mutex> lk(g_src_mutex);
		list = g_live_sources;
	}
	for (struct pdf_source *s : list) {
		if (!s || !s->reset_on_scene || !s->doc || s->pageCount <= 0)
			continue;
		int cur = (int)obs_data_get_int(s->settings, "page");
		s->acc = 0;
		if (cur == 1 && s->curPage == 1) {
			continue;
		}
		obs_data_set_int(s->settings, "page", 1);
		obs_source_update(s->source, s->settings);
		blog(LOG_INFO,
		     "[pdf-presenter] 切换场景：演示文稿已复位到第 1 页");
	}
}

static void frontend_event_cb(enum obs_frontend_event event, void *ptr)
{
	UNUSED_PARAMETER(ptr);
	if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED)
		scene_reset_all();
#ifdef PDF_USE_QT
	else if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING)
		start_page_overlay();
	else if (event == OBS_FRONTEND_EVENT_EXIT)
		stop_page_overlay();
#endif
}

/* 默认按键绑定：只有用户没自己绑过才写入，避免覆盖自定义热键 */
static void bind_default_key(obs_hotkey_id id, const char *key_name)
{
	if (id == OBS_INVALID_HOTKEY_ID)
		return;
	obs_data_array_t *cur = obs_hotkey_save(id);
	if (cur) {
		bool has = obs_data_array_count(cur) > 0;
		obs_data_array_release(cur);
		if (has)
			return;
	}
	obs_data_array_t *arr = obs_data_array_create();
	obs_data_t *b = obs_data_create();
	obs_data_set_string(b, "key", key_name);
	obs_data_array_push_back(arr, b);
	obs_data_release(b);
	obs_hotkey_load(id, arr);
	obs_data_array_release(arr);
}

static void *create(obs_data_t *settings, obs_source_t *source)
{
	struct pdf_source *s = new struct pdf_source();
	s->source = source;
	s->settings = settings;
	obs_data_addref(s->settings);

	obs_source_update(s->source, s->settings);

	obs_hotkey_register_source(source, "obs-pdf-presenter.next",
				   obs_module_text("Hotkey.Next"), hotkey_next, s);
	obs_hotkey_register_source(source, "obs-pdf-presenter.prev",
				   obs_module_text("Hotkey.Prev"), hotkey_prev, s);
	obs_hotkey_register_source(source, "obs-pdf-presenter.show",
				   obs_module_text("Hotkey.Show"), hotkey_show, s);
	obs_hotkey_register_source(source, "obs-pdf-presenter.hide",
				   obs_module_text("Hotkey.Hide"), hotkey_hide, s);
	obs_hotkey_register_source(source, "obs-pdf-presenter.restart",
				   obs_module_text("Hotkey.Restart"),
				   hotkey_restart, s);

	{
		std::lock_guard<std::mutex> lk(g_src_mutex);
		g_live_sources.push_back(s);
	}
	return s;
}

static void destroy(void *data)
{
	struct pdf_source *s = (struct pdf_source *)data;
	if (!s)
		return;
	{
		std::lock_guard<std::mutex> lk(g_src_mutex);
		g_live_sources.erase(
			std::remove(g_live_sources.begin(), g_live_sources.end(), s),
			g_live_sources.end());
	}
#ifdef PDF_USE_QT
	if (g_overlay_src == s) {
		g_overlay_src = nullptr;
		g_overlay_cur = 0;
		g_overlay_total = 0;
	}
#endif
	if (s->cw)
		close_ctrl_window(s);
	if (s->doc && !g_pdfium_shutdown.load())
		pFPDF_CloseDocument(s->doc);
	if (s->tex)
		gs_texture_destroy(s->tex);
	obs_data_release(s->settings);
	delete s;
}

/* ============================= 模块注册 ============================= */
static struct obs_source_info source_info = {};
static bool registered = false;

/* 多视图场景切换窗口（obs-scene-multiview.cpp） */
bool multiview_module_load(void);
void multiview_module_unload(void);

/* ---------- 全局翻页热键（PageDown / PageUp）：只翻当前场景里的演示文稿 ---------- */
static obs_hotkey_id g_hk_next = OBS_INVALID_HOTKEY_ID;
static obs_hotkey_id g_hk_prev = OBS_INVALID_HOTKEY_ID;

static void global_step(int delta)
{
	std::vector<struct pdf_source *> list;
	{
		std::lock_guard<std::mutex> lk(g_src_mutex);
		list = g_live_sources;
	}
	for (struct pdf_source *s : list) {
		if (!s || !s->doc || s->pageCount <= 0)
			continue;
		if (!source_in_current_scene(s->source))
			continue;
		advance(s, delta);
	}
}

static void global_hotkey_next(void *data, obs_hotkey_id id,
			       obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		global_step(1);
}

static void global_hotkey_prev(void *data, obs_hotkey_id id,
			       obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		global_step(-1);
}

bool obs_module_load(void)
{
	/* 定位插件目录，供 pdfium.dll 使用 */
	obs_module_t *mod = obs_current_module();
	const char *bin = mod ? obs_get_module_binary_path(mod) : nullptr;
	if (bin) {
		std::string b = bin;
		size_t p = b.find_last_of("/\\");
		g_module_dir = (p == std::string::npos) ? b : b.substr(0, p);
		g_module_dir = normalize_path(g_module_dir);
	}

	load_pdfium();

	source_info.id = "obs_pdf_presenter_source";
	source_info.type = OBS_SOURCE_TYPE_INPUT;
	source_info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CONTROLLABLE_MEDIA;
	source_info.get_name = get_name;
	source_info.create = create;
	source_info.destroy = destroy;
	source_info.get_width = get_width;
	source_info.get_height = get_height;
	source_info.get_defaults = get_defaults;
	source_info.get_properties = get_properties;
	source_info.update = update;
	source_info.video_render = video_render;
	source_info.video_tick = video_tick;

	source_info.media_play_pause = media_play_pause;
	source_info.media_restart = media_restart;
	source_info.media_stop = media_stop;
	source_info.media_next = media_next;
	source_info.media_previous = media_previous;
	source_info.media_get_duration = media_get_duration;
	source_info.media_get_time = media_get_time;
	source_info.media_set_time = media_set_time;
	source_info.media_get_state = media_get_state;

	obs_register_source(&source_info);
	registered = true;
	multiview_module_load();

	/* 全局翻页热键，默认 PageDown / PageUp，只作用于当前场景里的演示文稿 */
	g_hk_next = obs_hotkey_register_frontend(
		"obs-pdf-presenter.global.next",
		obs_module_text("Hotkey.GlobalNext"), global_hotkey_next,
		nullptr);
	g_hk_prev = obs_hotkey_register_frontend(
		"obs-pdf-presenter.global.prev",
		obs_module_text("Hotkey.GlobalPrev"), global_hotkey_prev,
		nullptr);
	bind_default_key(g_hk_next, "OBS_KEY_PAGEDOWN");
	bind_default_key(g_hk_prev, "OBS_KEY_PAGEUP");

	obs_frontend_add_event_callback(frontend_event_cb, nullptr);

#ifdef PDF_USE_QT
	start_page_overlay(); /* 若前端已就绪，立即开始覆盖进度条 */
#endif

	blog(LOG_INFO, "[pdf-presenter] 演示文稿播放器插件已加载 (v%s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	/* 先标记「pdfium 不可再用」：OBS 退出时来源是在任务线程上延迟销毁的，
	 * 若在这里就 FPDF_DestroyLibrary，随后 destroy() 再碰 pdfium 会崩。
	 * 库本身由进程退出时统一卸载，内存由系统回收，不需要手动 Destroy。 */
	g_pdfium_shutdown = true;

	obs_frontend_remove_event_callback(frontend_event_cb, nullptr);
#ifdef PDF_USE_QT
	stop_page_overlay();
#endif
	multiview_module_unload();
	registered = false;
	blog(LOG_INFO, "[pdf-presenter] 插件已卸载");
}
