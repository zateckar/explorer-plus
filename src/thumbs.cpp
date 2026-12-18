#include "thumbs.h"
#include <thread>
#include <condition_variable>
#include <memory>
#include <unordered_set>

// Thumbnails for the Medium (48px), Large (96px) and Extra large (256px) icon views,
// extracted by a small pool of worker threads. Requests are served newest-first so
// the rows being looked at win.

// each pane has its own image lists and request ids
static HIMAGELIST s_lists[kPanes][4] = {};   // index by View::thumbsExtra (1..3)
static int thumb_px(int extra) { return extra == 2 ? 256 : extra == 3 ? 48 : 96; }
static std::atomic<UINT> s_opId[kPanes] = { 1, 1 };
static HIMAGELIST* lists() { return s_lists[g_pane->index]; }

struct ThumbReq {
    int pane = 0;
    UINT opId = 0;
    ULONGLONG sig = 0;
    int px = 96;
    int extra = 1;
    PIDLIST_ABSOLUTE abs = nullptr;   // owned
    int row = -1;                     // the row it was asked for (a hint: the list may have moved)
};
struct ThumbResult {
    int pane;
    UINT opId;
    ULONGLONG sig;
    int extra;
    HBITMAP hbm;                   // px*px 32bpp, owned
    int row;
};

static std::mutex s_qMx;
static std::condition_variable s_qCv;
static std::deque<ThumbReq*> s_queue;
static bool s_poolStarted = false;

// Fit `src` into a px*px transparent 32bpp DIB (image lists need fixed-size images).
static HBITMAP square_bitmap(HBITMAP src, int px) {
    BITMAP bm{};
    if (!GetObjectW(src, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return nullptr;
    int w = std::min<int>(bm.bmWidth, px), h = std::min<int>(bm.bmHeight, px);
    std::vector<DWORD> pix((size_t)bm.bmWidth * bm.bmHeight);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = bm.bmWidth;
    bi.bmiHeader.biHeight = -bm.bmHeight;     // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(nullptr);
    int got = GetDIBits(dc, src, 0, bm.bmHeight, pix.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    if (!got) return nullptr;
    // photos often come back with an all-zero alpha channel: treat as opaque
    bool anyAlpha = false;
    for (DWORD p : pix) if (p & 0xFF000000) { anyAlpha = true; break; }

    BITMAPINFO bo = bi;
    bo.bmiHeader.biWidth = px;
    bo.bmiHeader.biHeight = -px;
    void* bits = nullptr;
    HBITMAP out = CreateDIBSection(nullptr, &bo, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!out) return nullptr;
    DWORD* dst = static_cast<DWORD*>(bits);
    memset(dst, 0, (size_t)px * px * 4);
    int ox = (px - w) / 2, oy = (px - h) / 2;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            DWORD p = pix[(size_t)y * bm.bmWidth + x];
            dst[(size_t)(y + oy) * px + (x + ox)] = anyAlpha ? p : (p | 0xFF000000);
        }
    return out;
}

static void apply_result(void* payload);

// a thumbnail provider that never returns (a damaged file, a share gone dead) holds its
// worker for good: one busy that long is retired (it ends if it ever comes back) and
// another takes its place, up to a limit of threads in all
struct Worker {
    std::atomic<ULONGLONG> since{ 0 };     // busy since (tick count); 0: waiting
    std::atomic<bool> retired{ false };
};
static std::vector<std::shared_ptr<Worker>> s_workers;     // (s_qMx) the ones not retired
static unsigned s_threads = 0;                              // (s_qMx) started in all
static const ULONGLONG kStuckMs = 20000;
static const unsigned kMaxThreads = 24;

static void pool_worker(std::shared_ptr<Worker> w) {
    ComInit ci;
    for (;;) {
        ThumbReq* r = nullptr;
        {
            std::unique_lock<std::mutex> lk(s_qMx);
            s_qCv.wait(lk, [&] { return !s_queue.empty() || w->retired; });
            if (w->retired) { --s_threads; return; }     // (it ends: its slot is free again)
            r = s_queue.back();            // newest first
            s_queue.pop_back();
            w->since = std::max<ULONGLONG>(1, GetTickCount64());
        }
        HBITMAP hbm = nullptr;
        if (r->opId == s_opId[r->pane].load()) {
            com_ptr<IShellItemImageFactory> f;
            if (SUCCEEDED(SHCreateItemFromIDList(r->abs, IID_PPV_ARGS(f.put()))) && f) {
                HBITMAP raw = nullptr;
                SIZE sz{ r->px, r->px };
                if (SUCCEEDED(f->GetImage(sz, SIIGBF_RESIZETOFIT, &raw)) && raw) {
                    hbm = square_bitmap(raw, r->px);
                    DeleteObject(raw);
                }
            }
        }
        CoTaskMemFree(r->abs);
        if (r->opId == s_opId[r->pane].load())
            post_async(apply_result, new ThumbResult{ r->pane, r->opId, r->sig, r->extra, hbm, r->row });
        else if (hbm)
            DeleteObject(hbm);
        delete r;
        w->since = 0;
    }
}

// (s_qMx held) the pool started, and a worker stuck in a provider replaced
static void staff_pool() {
    auto start = [] {
        auto w = std::make_shared<Worker>();
        try { std::thread(pool_worker, w).detach(); } catch (...) { return; }
        s_workers.push_back(w);
        ++s_threads;
    };
    if (!s_poolStarted) {
        s_poolStarted = true;
        unsigned n = std::max(2u, std::min(4u, std::thread::hardware_concurrency()));
        for (unsigned i = 0; i < n; ++i) start();
        return;
    }
    ULONGLONG now = GetTickCount64();
    for (size_t i = 0; i < s_workers.size();) {
        ULONGLONG since = s_workers[i]->since;
        if (since && now - since > kStuckMs && s_threads < kMaxThreads) {
            s_workers[i]->retired = true;
            s_workers.erase(s_workers.begin() + i);
            start();
        } else ++i;
    }
}

// Scrolling through thousands of photos asks for every row that passes by; the oldest
// requests are for rows long gone from the screen. Beyond this many waiting, they are
// dropped and their rows ask again if they come back into view.
static const size_t kMaxQueued = 512, kDropSlack = 256;

// (UI thread, g_pane->itemsMx held: from LVN_GETDISPINFO)
static void enqueue(ThumbReq* r) {
    std::vector<ThumbReq*> dropped;
    {
        std::lock_guard<std::mutex> lk(s_qMx);
        staff_pool();
        s_queue.push_back(r);
        if (s_queue.size() > kMaxQueued + kDropSlack) {
            while (s_queue.size() > kMaxQueued) {
                dropped.push_back(s_queue.front());
                s_queue.pop_front();
            }
        }
    }
    s_qCv.notify_one();
    if (dropped.empty()) return;
    std::unordered_set<ULONGLONG> sigs[kPanes];
    for (ThumbReq* d : dropped) {
        if (d->opId == s_opId[d->pane].load()) sigs[d->pane].insert(d->sig);
        CoTaskMemFree(d->abs);
        delete d;
    }
    // not requested any more: asked again when shown (the other pane's items too: only
    // this thread changes them)
    for (Pane& p : g_panes)
        for (Item* it : p.items)
            if (sigs[p.index].count(it->sig)) {
                int queued = 1;
                it->thumbReady.compare_exchange_strong(queued, 0);
            }
}

static void drop_queued() {                    // (g_pane's requests)
    std::lock_guard<std::mutex> lk(s_qMx);
    std::erase_if(s_queue, [](ThumbReq* r) {
        if (r->pane != g_pane->index) return false;
        CoTaskMemFree(r->abs);
        delete r;
        return true;
    });
}

static HIMAGELIST ensure_list(int extra) {
    if (extra < 1 || extra > 3) return nullptr;
    if (!lists()[extra]) {
        int px = thumb_px(extra);
        lists()[extra] = ImageList_Create(px, px, ILC_COLOR32, 32, 64);
    }
    return lists()[extra];
}

void thumb_reset_for_new_folder() {
    ++s_opId[g_pane->index];
    drop_queued();
    for (int e = 1; e <= 3; ++e)
        if (lists()[e]) ImageList_SetImageCount(lists()[e], 0);
    // items carry their own thumbReady/thumbIndex; reset them for the current listing
    std::lock_guard<std::mutex> lk(g_pane->itemsMx);
    for (Item* it : g_pane->items) { it->thumbReady.store(0); it->thumbIndex = -1; }
}

// the image list may hold this many thumbnails (~256 MB): beyond it they start over —
// the rows on screen ask again (scrolling through thousands of photos)
static int max_images(int extra) { int px = thumb_px(extra); return (256 << 20) / (px * px * 4); }

// A refresh of the same folder: the new items kept their thumbnails (enum_apply_op
// carried them over), only the requests still queued are for the old ones. Images of
// items that went stay in the list until it is worth starting over.
void thumb_keep_for_refresh(size_t kept) {
    ++s_opId[g_pane->index];
    drop_queued();
    HIMAGELIST il = g_pane->view.thumbsExtra ? lists()[g_pane->view.thumbsExtra] : nullptr;
    int count = il ? ImageList_GetImageCount(il) : 0;
    if (count > 2 * (int)kept + 512 || count >= max_images(g_pane->view.thumbsExtra)) thumb_reset_for_new_folder();
}

// Called with g_pane->itemsMx held (from LVN_GETDISPINFO).
void thumb_get_or_request(Item* it, int row, int* outImageIndex) {
    *outImageIndex = -1;
    int extra = g_pane->view.thumbsExtra;
    if (!it || !extra) return;
    if (it->thumbReady.load() == 2) { *outImageIndex = it->thumbIndex; return; }
    int expected = 0;
    if (!it->thumbReady.compare_exchange_strong(expected, 1)) return;
    ThumbReq* r = new ThumbReq;
    r->pane = g_pane->index;
    r->opId = s_opId[g_pane->index].load();
    r->sig = it->sig;
    r->px = thumb_px(extra);
    r->extra = extra;
    r->row = row;
    r->abs = ILCombine(g_pane->current, it->pidl);
    if (!r->abs) { delete r; it->thumbReady.store(0); return; }
    enqueue(r);
}

static void apply_result(void* payload) {
    ThumbResult* m = static_cast<ThumbResult*>(payload);
    PaneScope ps(&g_panes[m->pane]);
    if (m->opId != s_opId[m->pane].load() || m->extra != g_pane->view.thumbsExtra) {
        if (m->hbm) DeleteObject(m->hbm);
        delete m;
        return;
    }
    HIMAGELIST il = ensure_list(m->extra);
    if (il && ImageList_GetImageCount(il) >= max_images(m->extra)) {
        // full: start over; the rows on screen ask again as they repaint
        if (m->hbm) DeleteObject(m->hbm);
        delete m;
        thumb_reset_for_new_folder();
        InvalidateRect(g_pane->list, nullptr, FALSE);
        return;
    }
    // find the row by signature (the list may have been re-sorted meanwhile); an item
    // that went meanwhile gets no slot in the image list
    int row = -1;
    {
        std::lock_guard<std::mutex> lk(g_pane->itemsMx);
        // the row it was asked for first (a scan of every row per thumbnail is quadratic)
        size_t hint = m->row >= 0 ? (size_t)m->row : g_pane->items.size();
        size_t found = g_pane->items.size();
        if (hint < g_pane->items.size() && g_pane->items[hint]->sig == m->sig) found = hint;
        for (size_t i = 0; found == g_pane->items.size() && i < g_pane->items.size(); ++i)
            if (g_pane->items[i]->sig == m->sig) found = i;
        if (found < g_pane->items.size()) {
            row = (int)found;
            int imgIndex = m->hbm && il ? ImageList_Add(il, m->hbm, nullptr) : -1;
            if (imgIndex >= 0) { g_pane->items[found]->thumbIndex = imgIndex; g_pane->items[found]->thumbReady.store(2); }
            // failure: leave "queued" so we don't retry forever; the row keeps its icon
        }
    }
    if (m->hbm) DeleteObject(m->hbm);
    if (row >= 0) ListView_RedrawItems(g_pane->list, row, row);
    delete m;
}

HIMAGELIST thumb_imagelist_for_current_view() {
    return ensure_list(g_pane->view.thumbsExtra);
}
