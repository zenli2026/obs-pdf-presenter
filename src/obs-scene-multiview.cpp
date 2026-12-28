/*
 * obs-scene-multiview —— OBS 原生「多视图场景切换」插件（Win32 版，不依赖 Qt）
 * 独立的浮动窗口：把当前场景集合里的所有场景按数量动态排成网格，
 * 每个格子显示场景实时缩略图与名称；点一下选中，按「切换」即把该
 * 场景设为主场景（也可双击直接切换）。场景数不限，格子自动排布。
 *
 * 缩略图渲染：在 OBS graphics 线程把每个场景渲染到纹理，再读回 CPU
 * 缓冲，UI 线程用 GDI 画进各格子。
 *
 * 本项目按 GNU GPL v2 协议开源。
 */
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <windows.h>
#include <windowsx.h>
#include <cstdio>
#include <vector>
#include <mutex>
#include <string>

/* UTF-8 -> 宽字符（本文件自用，避免依赖主插件的私有函数） */
static std::wstring utf8_to_wide(const char *s)
{
	if (!s || !*s)
		return std::wstring();
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
	if (n <= 0)
		return std::wstring();
	std::wstring r((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s, -1, &r[0], n);
	return r;
}

/* ---------------------- 场景缩略图渲染 ---------------------- */

struct scene_tile {
	obs_source_t *scene = nullptr;
	obs_view_t *view = nullptr;      /* 该场景专属视图（激活子源以便渲染） */
	gs_texrender_t *trBase = nullptr; /* 原生画幅纹理渲染器 */
	uint32_t sceneW = 0;              /* 场景原始画幅宽 */
	uint32_t sceneH = 0;              /* 场景原始画幅高 */
	gs_texture_t *texThumb = nullptr; /* 缩略图纹理（GPU 下采样目标） */
	gs_stagesurf_t *stage = nullptr;
	unsigned char *buf = nullptr; /* texW*texH*4 RGBA 缓冲 */
	int texW = 0;
	int texH = 0;
	bool ready = false; /* buf 已有本次渲染结果 */
	HWND hwnd = nullptr;
};

#define THUMB_MAX_H 180 /* 缩略图最大高度像素 */

#define IDC_SWITCH 1001
#define IDC_REFRESH 1002
#define IDC_RESET 1003
#define TIMER_RENDER 1

/* 供热键线程投递到 UI 线程的自定义消息 */
#define MV_MSG_TOGGLE (WM_APP + 11)
#define MV_MSG_RESET (WM_APP + 12)

/* 网格布局参数 */
#define TILE_W 220
#define TILE_H 150
#define GAP 8
#define TOPBAR_H 34
#define MARGIN 10

struct multiview_ctx {
	HWND win = nullptr;
	HWND statusLabel = nullptr;
	HWND switchBtn = nullptr;
	HWND refreshBtn = nullptr;
	HWND resetBtn = nullptr;
	HWND gridHost = nullptr;
	HWND dispatch = nullptr; /* 消息窗口：热键线程 -> UI 线程 */
	obs_hotkey_id hkToggle = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hkReset = OBS_INVALID_HOTKEY_ID;

	std::mutex mtx;
	std::vector<scene_tile> tiles;
	obs_source_t *selected = nullptr;
	obs_source_t *currentScene = nullptr; /* 当前输出场景（红框） */
	int selectedIndex = -1;
	int cols = 4;
	int scrollPos = 0;
	int rows = 0;
	bool winOpen = false;

	HFONT font = nullptr;
	HFONT fontBig = nullptr;
};

static multiview_ctx *g_ctx = nullptr;

/* 在一个场景上渲染并下采样为缩略图（必须在 graphics 线程调用） */
static void render_one_tile(scene_tile &t)
{
	if (!t.view || !t.trBase || !t.texThumb || !t.stage)
		return;
	/* 1) 在原生画幅纹理上渲染场景（obs_view 已激活子源） */
	if (gs_texrender_begin(t.trBase, t.sceneW, t.sceneH)) {
		obs_view_render(t.view);
		gs_texrender_end(t.trBase);
	}
	gs_texture_t *full = gs_texrender_get_texture(t.trBase);
	if (!full)
		return;

	/* 2) GPU 下采样到缩略图纹理 */
	gs_set_render_target(t.texThumb, nullptr);
	gs_viewport_push();
	gs_set_viewport(0, 0, t.texW, t.texH);
	gs_ortho(0.0f, (float)t.texW, 0.0f, (float)t.texH, -100.0f, 100.0f);
	gs_effect_t *eff = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_technique_t *tech = gs_effect_get_technique(eff, "Draw");
	gs_effect_set_texture(gs_effect_get_param_by_name(eff, "image"), full);
	gs_technique_begin(tech);
	gs_technique_begin_pass(tech, 0);
	gs_draw_sprite(full, 0, (uint32_t)t.texW, (uint32_t)t.texH);
	gs_technique_end_pass(tech);
	gs_technique_end(tech);
	gs_viewport_pop();
	gs_set_render_target(nullptr, nullptr);
	gs_flush();

	/* 3) 读回缩略图像素 */
	gs_stage_texture(t.stage, t.texThumb);
	unsigned char *ptr = nullptr;
	uint32_t linesize = 0;
	if (gs_stagesurface_map(t.stage, &ptr, &linesize)) {
		unsigned char *dst = t.buf;
		for (int y = 0; y < t.texH; y++) {
			memcpy(dst, ptr + (size_t)y * linesize,
			       (size_t)t.texW * 4);
			dst += (size_t)t.texW * 4;
		}
		gs_stagesurface_unmap(t.stage);
		t.ready = true;
	}
}

/* graphics 线程任务：渲染所有场景缩略图 */
static void render_all_task(void *param)
{
	multiview_ctx *ctx = (multiview_ctx *)param;
	std::lock_guard<std::mutex> lk(ctx->mtx);
	for (auto &t : ctx->tiles)
		render_one_tile(t);
}

/* 创建/更新纹理与 stage（必须在 graphics 线程） */
static void setup_textures_task(void *param)
{
	multiview_ctx *ctx = (multiview_ctx *)param;
	std::lock_guard<std::mutex> lk(ctx->mtx);
	for (auto &t : ctx->tiles) {
		if (!t.trBase) {
			if (t.sceneW == 0 || t.sceneH == 0) {
				t.sceneW = 1920;
				t.sceneH = 1080;
			}
			t.trBase = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		}
		if (!t.texThumb)
			t.texThumb = gs_texture_create((uint32_t)t.texW,
						       (uint32_t)t.texH, GS_RGBA, 1,
						       nullptr, GS_RENDER_TARGET);
		if (!t.stage)
			t.stage = gs_stagesurface_create((uint32_t)t.texW,
							  (uint32_t)t.texH, GS_RGBA);
	}
}

/* 释放全部 tiles 的 GPU 资源与缓冲（必须在 graphics 线程） */
static void release_tiles_task(void *param)
{
	multiview_ctx *ctx = (multiview_ctx *)param;
	std::lock_guard<std::mutex> lk(ctx->mtx);
	for (auto &t : ctx->tiles) {
		if (t.view)
			obs_view_destroy(t.view);
		if (t.trBase)
			gs_texrender_destroy(t.trBase);
		if (t.texThumb)
			gs_texture_destroy(t.texThumb);
		if (t.stage)
			gs_stagesurface_destroy(t.stage);
		if (t.buf)
			bfree(t.buf);
		if (t.scene)
			obs_source_release(t.scene);
	}
	ctx->tiles.clear();
	ctx->currentScene = nullptr;
}

/* ---------------------- GDI 绘制 ---------------------- */

static void tile_paint(multiview_ctx *ctx, HWND hwnd, int index)
{
	scene_tile &t = ctx->tiles[index];
	PAINTSTRUCT ps;
	HDC hdc = BeginPaint(hwnd, &ps);
	RECT rc;
	GetClientRect(hwnd, &rc);

	/* 背景 */
	HBRUSH bg = CreateSolidBrush(RGB(40, 40, 40));
	FillRect(hdc, &rc, bg);
	DeleteObject(bg);

	/* 缩略图 */
	{
		std::lock_guard<std::mutex> lk(ctx->mtx);
		if (t.ready && t.buf) {
			BITMAPINFO bmi = {};
			bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bmi.bmiHeader.biWidth = t.texW;
			bmi.bmiHeader.biHeight = -t.texH; /* top-down */
			bmi.bmiHeader.biPlanes = 1;
			bmi.bmiHeader.biBitCount = 32;
			bmi.bmiHeader.biCompression = BI_BITFIELDS;
			((DWORD *)&bmi.bmiColors)[0] = 0x00FF0000; /* R */
			((DWORD *)&bmi.bmiColors)[1] = 0x0000FF00; /* G */
			((DWORD *)&bmi.bmiColors)[2] = 0x000000FF; /* B */
			int iw = rc.right - rc.left;
			int ih = rc.bottom - rc.top;
			SetStretchBltMode(hdc, HALFTONE);
			StretchDIBits(hdc, 0, 0, iw, ih - 20, 0, 0, t.texW, t.texH,
				      t.buf, &bmi, DIB_RGB_COLORS, SRCCOPY);
		}
	}
	/* 场景名 */
	if (t.scene) {
		SetTextColor(hdc, RGB(230, 230, 230));
		SetBkMode(hdc, TRANSPARENT);
		RECT tr = {0, rc.bottom - 18, rc.right, rc.bottom};
		HGDIOBJ of = SelectObject(hdc, ctx->font);
		DrawTextW(hdc, utf8_to_wide(obs_source_get_name(t.scene)).c_str(),
			  -1, &tr,
			  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
		SelectObject(hdc, of);
	}

	/* 边框：当前输出=红，选中=蓝（当前优先） */
	bool isCurrent = (ctx->currentScene == t.scene);
	bool isSelected = (index == ctx->selectedIndex);
	if (isCurrent || isSelected) {
		HGDIOBJ oldP = nullptr, oldB = nullptr;
		HPEN pen;
		if (isCurrent)
			pen = CreatePen(PS_SOLID, 3, RGB(232, 28, 28)); /* 红 */
		else
			pen = CreatePen(PS_SOLID, 2, RGB(38, 160, 218)); /* 蓝 */
		HBRUSH nul = (HBRUSH)GetStockObject(NULL_BRUSH);
		oldP = SelectObject(hdc, pen);
		oldB = SelectObject(hdc, nul);
		RECT fr = rc;
		fr.left += 1;
		fr.top += 1;
		fr.right -= 1;
		fr.bottom -= 1;
		Rectangle(hdc, fr.left, fr.top, fr.right, fr.bottom);
		SelectObject(hdc, oldP);
		SelectObject(hdc, oldB);
		DeleteObject(pen);
	}
	EndPaint(hwnd, &ps);
}

/* ---------------------- 窗口过程 ---------------------- */

static void select_tile(multiview_ctx *ctx, HWND hwnd)
{
	int index = (int)GetWindowLongPtrW(hwnd, GWLP_USERDATA) - 1;
	if (index < 0 || index >= (int)ctx->tiles.size())
		return;
	ctx->selected = ctx->tiles[index].scene;
	ctx->selectedIndex = index;
	EnableWindow(ctx->switchBtn, TRUE);
	/* 重画所有格子刷新选中框 */
	for (size_t i = 0; i < ctx->tiles.size(); i++)
		if (ctx->tiles[i].hwnd)
			InvalidateRect(ctx->tiles[i].hwnd, nullptr, TRUE);
}

static void switch_to_tile(multiview_ctx *ctx, HWND hwnd)
{
	int index = (int)GetWindowLongPtrW(hwnd, GWLP_USERDATA) - 1;
	if (index < 0 || index >= (int)ctx->tiles.size())
		return;
	ctx->selected = ctx->tiles[index].scene;
	ctx->selectedIndex = index;
	obs_frontend_set_current_scene(ctx->selected);
	ctx->currentScene = ctx->selected;
	SetWindowTextW(ctx->statusLabel,
		       (L"已切换到：" +
			utf8_to_wide(obs_source_get_name(ctx->selected)))
			       .c_str());
}

static LRESULT CALLBACK tile_wndproc(HWND hwnd, UINT msg, WPARAM wParam,
				     LPARAM lParam)
{
	multiview_ctx *ctx = g_ctx;
	switch (msg) {
	case WM_PAINT: {
		int index = (int)GetWindowLongPtrW(hwnd, GWLP_USERDATA) - 1;
		if (ctx && index >= 0 && index < (int)ctx->tiles.size())
			tile_paint(ctx, hwnd, index);
		return 0;
	}
	case WM_LBUTTONUP:
		if (ctx)
			select_tile(ctx, hwnd);
		return 0;
	case WM_LBUTTONDBLCLK:
		if (ctx)
			switch_to_tile(ctx, hwnd);
		return 0;
	case WM_ERASEBKGND:
		return 1;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* 布局：根据窗口大小摆放顶部栏与网格区域，并排列格子 */
static void layout_tiles(multiview_ctx *ctx)
{
	if (!ctx->win)
		return;
	RECT cr;
	GetClientRect(ctx->win, &cr);
	int w = cr.right - cr.left;
	int h = cr.bottom - cr.top;
	int top = 4;
	SetWindowPos(ctx->statusLabel, nullptr, 8, top, w - 380, 24, SWP_NOZORDER);
	SetWindowPos(ctx->resetBtn, nullptr, w - 280, top - 3, 80, 26,
		     SWP_NOZORDER);
	SetWindowPos(ctx->refreshBtn, nullptr, w - 190, top - 3, 80, 26,
		     SWP_NOZORDER);
	SetWindowPos(ctx->switchBtn, nullptr, w - 100, top - 3, 90, 26,
		     SWP_NOZORDER);
	SetWindowPos(ctx->gridHost, nullptr, 0, TOPBAR_H, w, h - TOPBAR_H,
		     SWP_NOZORDER);

	size_t n = ctx->tiles.size();
	int cols = (n >= 8) ? 5 : ((n >= 4) ? 4 : 3);
	if (cols < 1)
		cols = 1;
	ctx->cols = cols;
	int rows = (int)((n + cols - 1) / cols);
	ctx->rows = rows;

	/* 可滚动内容高度 */
	int hostH = (h - TOPBAR_H);
	int contentH = rows * (TILE_H + GAP) + MARGIN * 2;
	int maxScroll = contentH - hostH;
	if (maxScroll < 0)
		maxScroll = 0;
	SCROLLINFO si = {};
	si.cbSize = sizeof(si);
	si.fMask = SIF_RANGE | SIF_PAGE;
	si.nMin = 0;
	si.nMax = contentH;
	si.nPage = hostH;
	SetScrollInfo(ctx->gridHost, SB_VERT, &si, TRUE);
	if (ctx->scrollPos > maxScroll)
		ctx->scrollPos = maxScroll;

	for (size_t i = 0; i < n; i++) {
		int r = (int)(i / cols);
		int c = (int)(i % cols);
		int x = MARGIN + c * (TILE_W + GAP);
		int y = MARGIN + r * (TILE_H + GAP) - ctx->scrollPos;
		if (ctx->tiles[i].hwnd)
			SetWindowPos(ctx->tiles[i].hwnd, nullptr, x, y, TILE_W,
				     TILE_H, SWP_NOZORDER);
	}
}

/* 重建 tiles 数组 + 格子窗口 + 布局 */
static void rebuild_grid(multiview_ctx *ctx)
{
	if (!ctx->gridHost)
		return;
	/* 释放上一批 GPU 资源（graphics 线程） */
	obs_queue_task(OBS_TASK_GRAPHICS, release_tiles_task, ctx, true);

	/* 销毁旧格子窗口 */
	for (auto &t : ctx->tiles)
		if (t.hwnd)
			DestroyWindow(t.hwnd);
	ctx->tiles.clear();
	ctx->selected = nullptr;
	ctx->selectedIndex = -1;
	EnableWindow(ctx->switchBtn, FALSE);

	obs_frontend_source_list list = {};
	obs_frontend_get_scenes(&list);
	size_t n = list.sources.num;
	ctx->tiles.resize(n);

	/* 创建格子窗口 */
	HINSTANCE inst = (HINSTANCE)GetModuleHandleW(nullptr);
	for (size_t i = 0; i < n; i++) {
		scene_tile &t = ctx->tiles[i];
		obs_source_t *sc = list.sources.array[i];
		t.scene = obs_source_get_ref(sc);
		t.view = obs_view_create();
		if (t.view)
			obs_view_set_source(t.view, 0, t.scene); /* 激活子源可渲染 */

		uint32_t sw = obs_source_get_width(sc);
		uint32_t sh = obs_source_get_height(sc);
		t.sceneW = sw;
		t.sceneH = sh;
		if (sw == 0 || sh == 0) {
			sw = 320;
			sh = 180;
		}
		int h = (int)sh, w = (int)sw;
		if (h > THUMB_MAX_H) {
			w = (int)((float)w * THUMB_MAX_H / h);
			h = THUMB_MAX_H;
		}
		t.texW = w;
		t.texH = h;
		t.buf = (unsigned char *)bmalloc((size_t)w * h * 4);
		t.hwnd = CreateWindowExW(0, L"MV_Tile", L"",
					 WS_CHILD | WS_VISIBLE | WS_TABSTOP,
					 0, 0, TILE_W, TILE_H, ctx->gridHost,
					 nullptr, inst, nullptr);
		if (t.hwnd) {
			SetWindowLongPtrW(t.hwnd, GWLP_USERDATA, (LONG_PTR)(i + 1));
			SetWindowFont(t.hwnd, ctx->font, TRUE);
		}
	}

	if (n == 0) {
		SetWindowTextW(ctx->statusLabel, L"当前没有场景");
	} else {
		wchar_t buf[64];
		swprintf_s(buf, L"共 %u 个场景（点一下选中，点「切换」切换，双击直接切换）",
			   (unsigned)n);
		SetWindowTextW(ctx->statusLabel, buf);
	}

	obs_frontend_source_list_free(&list);

	/* 创建纹理并渲染一次 */
	obs_queue_task(OBS_TASK_GRAPHICS, setup_textures_task, ctx, true);
	obs_queue_task(OBS_TASK_GRAPHICS, render_all_task, ctx, true);
	layout_tiles(ctx);
	for (auto &t : ctx->tiles)
		if (t.hwnd)
			InvalidateRect(t.hwnd, nullptr, TRUE);
}

static void on_refresh(multiview_ctx *ctx)
{
	rebuild_grid(ctx);
}

/* 重置：窗口回默认大小并居中、滚动归零、清除选中、重新枚举场景 */
static void on_reset(multiview_ctx *ctx)
{
	if (!ctx->win)
		return;
	ctx->scrollPos = 0;
	if (ctx->gridHost) {
		SCROLLINFO si = {};
		si.cbSize = sizeof(si);
		si.fMask = SIF_POS;
		si.nPos = 0;
		SetScrollInfo(ctx->gridHost, SB_VERT, &si, TRUE);
	}
	/* 默认 1160x700，居中于当前显示器 */
	int scrW = GetSystemMetrics(SM_CXSCREEN);
	int scrH = GetSystemMetrics(SM_CYSCREEN);
	int w = 1160, h = 700;
	if (scrW < 1200)
		w = scrW - 80;
	if (scrH < 760)
		h = scrH - 80;
	SetWindowPos(ctx->win, HWND_TOP, (scrW - w) / 2, (scrH - h) / 2, w, h,
		     SWP_SHOWWINDOW);
	rebuild_grid(ctx);
	SetWindowTextW(ctx->statusLabel, L"已重置面板");
}

static void on_switch(multiview_ctx *ctx)
{
	if (!ctx->selected)
		return;
	obs_frontend_set_current_scene(ctx->selected);
	ctx->currentScene = ctx->selected;
	SetWindowTextW(ctx->statusLabel,
		       (L"已切换到：" +
			utf8_to_wide(obs_source_get_name(ctx->selected)))
			       .c_str());
}

static void close_window(multiview_ctx *ctx);
static void hide_window(multiview_ctx *ctx);
static void show_window(multiview_ctx *ctx);

static LRESULT CALLBACK main_wndproc(HWND hwnd, UINT msg, WPARAM wParam,
				     LPARAM lParam)
{
	multiview_ctx *ctx = g_ctx;
	switch (msg) {
	case WM_COMMAND:
		if (LOWORD(wParam) == IDC_SWITCH && ctx)
			on_switch(ctx);
		else if (LOWORD(wParam) == IDC_REFRESH && ctx)
			on_refresh(ctx);
		else if (LOWORD(wParam) == IDC_RESET && ctx)
			on_reset(ctx);
		return 0;
	case WM_SIZE:
		if (ctx)
			layout_tiles(ctx);
		return 0;
	case WM_VSCROLL: {
		if (!ctx)
			break;
		SCROLLINFO si = {};
		si.cbSize = sizeof(si);
		si.fMask = SIF_ALL;
		GetScrollInfo(ctx->gridHost, SB_VERT, &si);
		int newPos = si.nPos;
		switch (LOWORD(wParam)) {
		case SB_LINEUP:
			newPos -= 12;
			break;
		case SB_LINEDOWN:
			newPos += 12;
			break;
		case SB_PAGEUP:
			newPos -= si.nPage;
			break;
		case SB_PAGEDOWN:
			newPos += si.nPage;
			break;
		case SB_THUMBTRACK:
		case SB_THUMBPOSITION:
			newPos = HIWORD(wParam);
			break;
		}
		if (newPos < si.nMin)
			newPos = si.nMin;
		if (newPos > si.nMax - (int)si.nPage)
			newPos = si.nMax - (int)si.nPage;
		ctx->scrollPos = newPos;
		SetScrollPos(ctx->gridHost, SB_VERT, newPos, TRUE);
		layout_tiles(ctx);
		InvalidateRect(ctx->gridHost, nullptr, TRUE);
		return 0;
	}
	case WM_TIMER:
		if (ctx && wParam == TIMER_RENDER) {
			ctx->currentScene = obs_frontend_get_current_scene();
			obs_queue_task(OBS_TASK_GRAPHICS, render_all_task, ctx,
				       false);
			for (auto &t : ctx->tiles)
				if (t.hwnd)
					InvalidateRect(t.hwnd, nullptr, TRUE);
		}
		return 0;
	case WM_CLOSE:
		/* 关闭按钮改为隐藏，便于热键随时唤回 */
		if (ctx)
			hide_window(ctx);
		return 0;
	case WM_DESTROY:
		if (ctx) {
			ctx->win = nullptr; /* 窗口已销毁 */
			ctx->winOpen = false;
		}
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* 打开/创建窗口 */
static void open_window(multiview_ctx *ctx)
{
	if (ctx->win) { /* 已创建过：直接显示 */
		ShowWindow(ctx->win, SW_SHOW);
		SetForegroundWindow(ctx->win);
		SetTimer(ctx->win, TIMER_RENDER, 300, nullptr);
		return;
	}

	HINSTANCE inst = (HINSTANCE)GetModuleHandleW(nullptr);
	ctx->font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
				OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
				CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
	ctx->fontBig =
		CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
			    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			    CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

	ctx->win = CreateWindowExW(0, L"MV_Window", L"多视图场景切换",
				   WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
				   CW_USEDEFAULT, CW_USEDEFAULT, 1160, 700,
				   nullptr, nullptr, inst, nullptr);
	if (!ctx->win)
		return;
	ctx->winOpen = true;

	ctx->statusLabel =
		CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 6, 6,
				600, 24, ctx->win, nullptr, inst, nullptr);
	ctx->resetBtn = CreateWindowExW(0, L"BUTTON", L"重置",
					WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
					0, 0, 80, 26, ctx->win,
					(HMENU)IDC_RESET, inst, nullptr);
	ctx->refreshBtn = CreateWindowExW(0, L"BUTTON", L"刷新",
					  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
					  0, 0, 80, 26, ctx->win,
					  (HMENU)IDC_REFRESH, inst, nullptr);
	ctx->switchBtn = CreateWindowExW(0, L"BUTTON", L"切换",
					 WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
					 0, 0, 90, 26, ctx->win,
					 (HMENU)IDC_SWITCH, inst, nullptr);
	ctx->gridHost = CreateWindowExW(WS_EX_CLIENTEDGE, L"MV_Grid", L"",
					WS_CHILD | WS_VISIBLE | WS_VSCROLL, 0,
					TOPBAR_H, 1160, 660, ctx->win, nullptr,
					inst, nullptr);

	SetWindowFont(ctx->statusLabel, ctx->font, TRUE);
	SetWindowFont(ctx->resetBtn, ctx->font, TRUE);
	SetWindowFont(ctx->refreshBtn, ctx->font, TRUE);
	SetWindowFont(ctx->switchBtn, ctx->font, TRUE);

	rebuild_grid(ctx);
	SetTimer(ctx->win, TIMER_RENDER, 300, nullptr);

	ShowWindow(ctx->win, SW_SHOW);
}

/* 显示（已创建则只唤出） */
static void show_window(multiview_ctx *ctx)
{
	open_window(ctx);
}

/* 隐藏：保留资源，停掉缩略图定时器，避免后台占用 */
static void hide_window(multiview_ctx *ctx)
{
	if (!ctx->win)
		return;
	KillTimer(ctx->win, TIMER_RENDER);
	ShowWindow(ctx->win, SW_HIDE);
}

static void toggle_window(multiview_ctx *ctx)
{
	if (ctx->win && IsWindowVisible(ctx->win))
		hide_window(ctx);
	else
		show_window(ctx);
}

static void close_window(multiview_ctx *ctx)
{
	if (!ctx->winOpen)
		return;
	ctx->winOpen = false;
	if (ctx->win)
		KillTimer(ctx->win, TIMER_RENDER);
	obs_queue_task(OBS_TASK_GRAPHICS, release_tiles_task, ctx, true);
	for (auto &t : ctx->tiles)
		if (t.hwnd)
			DestroyWindow(t.hwnd);
	ctx->tiles.clear();
	if (ctx->font)
		DeleteObject(ctx->font);
	if (ctx->fontBig)
		DeleteObject(ctx->fontBig);
	ctx->font = nullptr;
	ctx->fontBig = nullptr;
	ctx->selected = nullptr;
	ctx->selectedIndex = -1;
	ctx->statusLabel = nullptr;
	ctx->switchBtn = nullptr;
	ctx->refreshBtn = nullptr;
	ctx->resetBtn = nullptr;
	ctx->gridHost = nullptr;
}

/* ---------------------- 插件入口（由主插件调用） ---------------------- */

static void open_multiview(void *data)
{
	multiview_ctx *ctx = (multiview_ctx *)data;
	open_window(ctx);
}

/* 热键回调（热键线程）：只投递消息，窗口操作留给 UI 线程 */
static void hotkey_toggle_cb(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey,
			     bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	multiview_ctx *ctx = (multiview_ctx *)data;
	if (pressed && ctx && ctx->dispatch)
		PostMessageW(ctx->dispatch, MV_MSG_TOGGLE, 0, 0);
}

static void hotkey_reset_cb(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey,
			    bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	multiview_ctx *ctx = (multiview_ctx *)data;
	if (pressed && ctx && ctx->dispatch)
		PostMessageW(ctx->dispatch, MV_MSG_RESET, 0, 0);
}

/* 消息窗口：把热键请求转到 UI 线程执行 */
static LRESULT CALLBACK dispatch_wndproc(HWND hwnd, UINT msg, WPARAM wParam,
					 LPARAM lParam)
{
	UNUSED_PARAMETER(hwnd);
	UNUSED_PARAMETER(wParam);
	UNUSED_PARAMETER(lParam);
	multiview_ctx *ctx = g_ctx;
	if (ctx) {
		if (msg == MV_MSG_TOGGLE)
			toggle_window(ctx);
		else if (msg == MV_MSG_RESET) {
			if (!ctx->win)
				open_window(ctx);
			if (ctx->win)
				on_reset(ctx);
		}
	}
	return 0;
}

bool multiview_module_load(void)
{
	HINSTANCE inst = (HINSTANCE)GetModuleHandleW(nullptr);
	WNDCLASSEXW tmp = {};
	tmp.cbSize = sizeof(tmp);
	if (!GetClassInfoExW(inst, L"MV_Window", &tmp)) {
		WNDCLASSW wc = {};
		wc.lpfnWndProc = main_wndproc;
		wc.hInstance = inst;
		wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
		wc.lpszClassName = L"MV_Window";
		RegisterClassW(&wc);
	}
	if (!GetClassInfoExW(inst, L"MV_Tile", &tmp)) {
		WNDCLASSW wt = {};
		wt.lpfnWndProc = tile_wndproc;
		wt.hInstance = inst;
		wt.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_HAND);
		wt.lpszClassName = L"MV_Tile";
		RegisterClassW(&wt);
	}
	if (!GetClassInfoExW(inst, L"MV_Grid", &tmp)) {
		WNDCLASSW wg = {};
		wg.lpfnWndProc = DefWindowProcW;
		wg.hInstance = inst;
		wg.hbrBackground = (HBRUSH)GetStockObject(COLOR_BTNFACE);
		wg.lpszClassName = L"MV_Grid";
		RegisterClassW(&wg);
	}
	if (!GetClassInfoExW(inst, L"MV_Dispatch", &tmp)) {
		WNDCLASSW wd = {};
		wd.lpfnWndProc = dispatch_wndproc;
		wd.hInstance = inst;
		wd.lpszClassName = L"MV_Dispatch";
		RegisterClassW(&wd);
	}

	g_ctx = new multiview_ctx();
	/* 常驻消息窗口，供热键线程投递 */
	g_ctx->dispatch = CreateWindowExW(0, L"MV_Dispatch", L"", 0, 0, 0, 0, 0,
					  HWND_MESSAGE, nullptr, inst, nullptr);

	obs_frontend_add_tools_menu_item("多视图场景切换（动态网格）", open_multiview,
					 g_ctx);

	/* 前端热键：显示/隐藏、重置 */
	g_ctx->hkToggle = obs_hotkey_register_frontend(
		"obs-pdf-presenter.multiview_toggle",
		obs_module_text("Hotkey.MultiviewToggle"), hotkey_toggle_cb, g_ctx);
	g_ctx->hkReset = obs_hotkey_register_frontend(
		"obs-pdf-presenter.multiview_reset",
		obs_module_text("Hotkey.MultiviewReset"), hotkey_reset_cb, g_ctx);
	return true;
}

void multiview_module_unload(void)
{
	if (g_ctx) {
		if (g_ctx->hkToggle != OBS_INVALID_HOTKEY_ID)
			obs_hotkey_unregister(g_ctx->hkToggle);
		if (g_ctx->hkReset != OBS_INVALID_HOTKEY_ID)
			obs_hotkey_unregister(g_ctx->hkReset);
		close_window(g_ctx);
		if (g_ctx->win)
			DestroyWindow(g_ctx->win);
		if (g_ctx->dispatch)
			DestroyWindow(g_ctx->dispatch);
		delete g_ctx;
		g_ctx = nullptr;
	}
	UnregisterClassW(L"MV_Window", (HINSTANCE)GetModuleHandleW(nullptr));
	UnregisterClassW(L"MV_Tile", (HINSTANCE)GetModuleHandleW(nullptr));
	UnregisterClassW(L"MV_Grid", (HINSTANCE)GetModuleHandleW(nullptr));
	UnregisterClassW(L"MV_Dispatch", (HINSTANCE)GetModuleHandleW(nullptr));
}
