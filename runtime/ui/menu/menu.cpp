// The in-game menu core: Dear ImGui state, the event queue the window adapter fills, gamepad navigation, the Vulkan back
// end on our device and the menu's pages. Free of any window system (menu.h). ImGui runs on the present path only,
// under gfx_present.c's present lock; the event functions only queue.
//
// The Vulkan set-up follows LAS Recomp's runtime/nvn/vulkan/imgui_glue.cpp (https://github.com/peiikai/LASRecomp @
// da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai): dynamic rendering into the swapchain
// image, an internal descriptor pool, vertex buffers rotated over more frames than are in flight.
#include <atomic>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "ui/menu/id_check.h"
#include "imgui_internal.h"   // SetFocusID, NavCursorVisible
#include "backends/imgui_impl_vulkan.h"
#include "ui/menu/pit_stop.h"
#include "ui/menu/menu_look.h"
#include "ui/menu/menu_notice.h"
#include "ui/menu/settings_tabs.h"
#include "ui/menu/option_rows.h"
#include "ui/menu/perf_lows.h"
#include "ui/menu/perf_hud.h"
#include "ui/menu/pit_mods.h"
#include "ui/menu/text_entry.h"

extern "C" {
#include "cfg.h"
#include "fs.h"
#include "hacks.h"
#include "input.h"
#include "input_map.h"
#include "perfmon.h"
#include "platform/platform.h"
#include "sysinfo.h"
#include "ui/menu/menu.h"
#include "ui_text.h"
#include "plugin/plugin.h"
#ifdef MKW_PS5_NATIVE
#include "platform/ps5_pad_speaker.h"
#endif
// host.h and vk.h pull in cpu.h, which is C only: the functions the menu needs from them, as declared there.
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vk_queue_lock(void);
void vk_queue_unlock(void);
}

// ---- open state, any thread
static std::atomic<int> g_open;     // the menu is open
static std::atomic<int> g_reset;    // opened or closed since the last laid-out frame: drop stale input
static std::atomic<MenuPlaceholderDraw> g_placeholder_fn;
static void *g_placeholder_ctx;

// g_open, the input block and the log line change together under open_lock, so they cannot disagree when the window thread
// (F1, Esc), the polling thread (combo) and the present path (Continue, B) race.
static PlatMutex open_lock = PLAT_MUTEX_INIT;

// want 0 or 1 sets the state; -1 flips it. Returns the new state.
static int change_open(int want) {
    plat_mutex_lock(&open_lock);
    int open = want < 0 ? !g_open.load() : want;
    if (g_open.load() != open) {
        g_open.store(open);
        g_reset.store(1);
        input_menu(open);
        rt_log("menu: %s", open ? "open" : "closed");
#ifdef MKW_PS5_NATIVE
        ps5_pad_speaker_chime(open ? PS5_CHIME_OPEN : PS5_CHIME_CLOSE);   // an atomic store; the speaker's thread plays it
#endif
    }
    plat_mutex_unlock(&open_lock);
    return open;
}

static void set_open(int open) { change_open(open); }

static int g_failed_flag();
extern "C" int menu_is_open(void) { return g_open.load(std::memory_order_relaxed); }
extern "C" void menu_toggle(void) {
    if (!g_failed_flag() && !text_entry_up()) change_open(-1);   // the number pad is modal, as the applet
}
extern "C" void menu_set_placeholder(MenuPlaceholderDraw fn, void *ctx) {
    g_placeholder_ctx = ctx;
    g_placeholder_fn.store(fn, std::memory_order_release);
}

// ---- events from the window adapter, queued while the menu or the number pad is up; the present path hands them to
// ImGui
enum { EV_KEY, EV_POS, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_MAX = 256 };
struct Ev { int type, a, b; float x, y; };
static PlatMutex ev_lock = PLAT_MUTEX_INIT;
static Ev ev_q[EV_MAX];
static int ev_n;

static void push(Ev e) {
    if (!menu_is_open() && !text_entry_up()) return;
    plat_mutex_lock(&ev_lock);
    if (e.type == EV_POS && ev_n && ev_q[ev_n - 1].type == EV_POS) ev_q[ev_n - 1] = e;   // only the newest position
    else if (ev_n < EV_MAX) ev_q[ev_n++] = e;
    plat_mutex_unlock(&ev_lock);
}

extern "C" void menu_event_key(int key, int down) { push({EV_KEY, key, down, 0, 0}); }
extern "C" void menu_event_mouse_pos(float x, float y) { push({EV_POS, 0, 0, x, y}); }
extern "C" void menu_event_mouse_button(int button, int down) { push({EV_BUTTON, button, down, 0, 0}); }
extern "C" void menu_event_wheel(float dx, float dy) { push({EV_WHEEL, 0, 0, dx, dy}); }
extern "C" void menu_event_focus(int focused) { push({EV_FOCUS, focused, 0, 0, 0}); }

static void drain_events(ImGuiIO &io) {
    Ev q[EV_MAX];
    plat_mutex_lock(&ev_lock);
    int n = ev_n;
    for (int i = 0; i < n; i++) q[i] = ev_q[i];
    ev_n = 0;
    plat_mutex_unlock(&ev_lock);
    for (int i = 0; i < n; i++) {
        const Ev &e = q[i];
        switch (e.type) {
        case EV_KEY: io.AddKeyEvent((ImGuiKey)e.a, e.b != 0); break;
        case EV_POS: io.AddMousePosEvent(e.x, e.y); break;
        case EV_BUTTON: io.AddMouseButtonEvent(e.a, e.b != 0); break;
        case EV_WHEEL: io.AddMouseWheelEvent(e.x, e.y); break;
        case EV_FOCUS: io.AddFocusEvent(e.a != 0); break;
        }
    }
}

// ---- gamepad navigation for the on-screen number pad (text_entry.cpp; Pit Stop reads input_menu_pad itself): the
// physical buttons (input_menu_pad) to ImGui's gamepad keys. The button the game reads as A activates (ImGui's FaceDown),
// the other face button of that pair cancels (FaceRight); Start is the number pad's OK.
static const struct { int pad; ImGuiKey key; } pad_keys[] = {
    {PAD_WEST, ImGuiKey_GamepadFaceLeft}, {PAD_NORTH, ImGuiKey_GamepadFaceUp}, {PAD_L, ImGuiKey_GamepadL1},
    {PAD_R, ImGuiKey_GamepadR1}, {PAD_ZL, ImGuiKey_GamepadL2}, {PAD_ZR, ImGuiKey_GamepadR2},
    {PAD_DPAD_LEFT, ImGuiKey_GamepadDpadLeft}, {PAD_DPAD_UP, ImGuiKey_GamepadDpadUp},
    {PAD_DPAD_RIGHT, ImGuiKey_GamepadDpadRight}, {PAD_DPAD_DOWN, ImGuiKey_GamepadDpadDown},
    {PAD_START, ImGuiKey_GamepadStart},
};
static uint32_t pad_prev;   // buttons at the last frame; a button held when the pad opened counts once released
static int stick_dir = -1;  // the D-pad position the left stick holds, -1 none

// The left stick moves the cursor as the D-pad does (ImGui's own stick handling only scrolls the page): past half way
// it holds the D-pad direction of its larger axis, kept until that axis falls under 0.35; ImGui repeats a held one.
static int stick_to_dpad(int32_t lx, int32_t ly) {
    float x = lx / 32767.0f, y = ly / 32767.0f;   // y up
    float along = stick_dir == PAD_DPAD_LEFT ? -x : stick_dir == PAD_DPAD_RIGHT ? x : stick_dir == PAD_DPAD_UP ? y
                : stick_dir == PAD_DPAD_DOWN ? -y : 0;
    if (stick_dir >= 0 && along > 0.35f) return stick_dir;
    if (fmaxf(fabsf(x), fabsf(y)) < 0.5f) return -1;
    return fabsf(x) > fabsf(y) ? (x < 0 ? PAD_DPAD_LEFT : PAD_DPAD_RIGHT) : (y > 0 ? PAD_DPAD_UP : PAD_DPAD_DOWN);
}

static void pad_events(ImGuiIO &io, int reset) {
    InputMenuPad mp = {};
    input_menu_pad(&mp);
    if (mp.connected) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    uint32_t b = mp.buttons;
    stick_dir = stick_to_dpad(mp.lx, mp.ly);
    if (stick_dir >= 0) b |= 1u << stick_dir;
    if (reset) {
        pad_prev = b;
        return;
    }
    int ok = mp.east_confirm ? PAD_EAST : PAD_SOUTH, back = mp.east_confirm ? PAD_SOUTH : PAD_EAST;
    const struct { int pad; ImGuiKey key; } face[2] = {{ok, ImGuiKey_GamepadFaceDown}, {back, ImGuiKey_GamepadFaceRight}};
    for (const auto &k : face)
        if ((b ^ pad_prev) & (1u << k.pad)) io.AddKeyEvent(k.key, (b & (1u << k.pad)) != 0);
    for (const auto &k : pad_keys)
        if ((b ^ pad_prev) & (1u << k.pad)) io.AddKeyEvent(k.key, (b & (1u << k.pad)) != 0);
    pad_prev = b;
}

// ---- ImGui and its Vulkan back end (present path)
static int g_ctx_ok;              // context made
static std::atomic<int> g_failed; // set-up failed for good (the menu stays closed)
static int g_failed_flag() { return g_failed.load(std::memory_order_relaxed); }
static int g_vk_ok;               // back end initialised for g_vk_fmt
static VkFormat g_vk_fmt;
static float g_font_scale;        // the scale of the uploaded font atlas; 0 when none is uploaded
static float g_style_scale;       // the scale the style was last sized for
static ImGuiStyle g_base_style;   // the menu's style at 1080 lines
static uint64_t g_last_ns;
static uint64_t g_cost_ns, g_cost_frames;   // CPU time of layout and recording while open, logged per 600 frames

static void make_context(void) {
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.BackendPlatformName = "mkw_menu";
    menu_look_style(g_base_style);
    ImGui::GetStyle() = g_base_style;
    ui_id_check_init();
    g_ctx_ok = 1;
}

static void vk_down(void) {
    if (!g_vk_ok) return;
    ImGui_ImplVulkan_Shutdown();
    g_vk_ok = 0;
    g_font_scale = 0;
}

static int vk_up(const MenuTarget *t) {
    if (g_vk_ok && g_vk_fmt == t->format) return 1;
    if (g_vk_ok) {   // the swapchain changed format: pipelines for the new one
        vk_queue_lock();
        vkQueueWaitIdle(t->queue);
        vk_queue_unlock();
        vk_down();
    }
    ImGui_ImplVulkan_InitInfo ii = {};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = t->instance;
    ii.PhysicalDevice = t->phys;
    ii.Device = t->device;
    ii.QueueFamily = t->queue_family;
    ii.Queue = t->queue;
    ii.DescriptorPoolSize = 16;
    ii.MinImageCount = 2;
    ii.ImageCount = 4;   // vertex buffers rotate per recorded frame: more than gfx_present.c's 2 frames in flight
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.UseDynamicRendering = true;
    g_vk_fmt = t->format;
    ii.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_vk_fmt;
    if (!ImGui_ImplVulkan_Init(&ii)) return 0;
    g_vk_ok = 1;
    return 1;
}

// Made again when the window height changes; the old texture goes after the queue is idle (CreateFontsTexture).
static int fonts_up(float scale) {
    menu_look_fonts(scale);
    pit_load_fonts(scale);
    vk_queue_lock();   // the upload submits on the queue and waits for it
    int ok = ImGui_ImplVulkan_CreateFontsTexture();
    vk_queue_unlock();
    ImFontAtlas *fa = ImGui::GetIO().Fonts;
    fa->ClearInputData();   // the glyphs are in the texture: the font files and the pixels are not needed again
    fa->ClearTexData();
    g_font_scale = ok ? scale : 0;
    return ok;
}

extern "C" void menu_vk_release(void) {
    if (g_ctx_ok) vk_down();
}

// ---- test hooks
// MKW_MENU_TEST=<frame>[:<frames per page>]: at that presented frame the menu opens on Display; each category stays
// <frames per page> frames (default 30) and its last frame's swapchain image goes to MKW_MENU_TEST_DIR (default: the
// working directory) as menu-test-<frame>-<page>.png; after the last category the menu closes.
// MKW_MENU_TEST_MODS=<mod>:<page>[/<entry>][;...]: with MKW_MENU_TEST, the pages shot are those mods' pages
// (pit_mods.cpp), one each, instead of Pit Stop's categories: menu-test-<frame>-<n>.png.
// MKW_MENU_TEST_SET=<frame>:<key>=<value>[,<key>=<value>...][;<frame>:...]: cfg_set of each key (MKW_ prefix
// optional) at that presented frame; changes live settings with no input, menu open or not. mkw.ini is written only by
// the pseudo-key SAVE=1 (cfg_save, as a row change does; a failed write shows the menu's save note).
enum { TEST_PAGE_FRAMES = 30, TEST_SETS = 16, TEST_MODS = 16 };
struct TestSet { uint64_t frame; char key[64], value[64]; };
static struct {
    int parsed;
    uint64_t at;          // MKW_MENU_TEST frame; 0 none
    uint64_t per_page;
    uint64_t opened;      // the frame the hook opened the menu; 0 not yet
    int page;             // the tab being shot; -1 none
    TestSet sets[TEST_SETS];
    int n_sets, next_set; // MKW_MENU_TEST_SET, in frame order
    char mods[TEST_MODS][128];
    int n_mods;           // MKW_MENU_TEST_MODS; 0: the categories
} g_test = {0, 0, 0, 0, -1, {}, 0, 0, {}, 0};

static int test_pages(void) { return g_test.n_mods ? g_test.n_mods : TAB_COUNT; }
// The page the test hook shows: a mod's (it opens it in pit_mods.cpp) or a category (pit_frame's test_page).
static int test_pit_page(void) {
    static int shown = -1;
    if (!g_test.n_mods || g_test.page < 0) return g_test.page;
    if (shown != g_test.page) {
        shown = g_test.page;
        if (!pit_mods_test_open(g_test.mods[g_test.page])) rt_log("menu: test hook: %s not shown", g_test.mods[g_test.page]);
    }
    return -1;   // pit_frame follows pit_mods_wanted to the mod screen
}

static void test_parse(void) {
    g_test.parsed = 1;
    if (const char *e = cfg_get("MKW_MENU_TEST")) {
        long long at = atoll(e), per = 0;
        if (const char *c = strchr(e, ':')) per = atoll(c + 1);
        g_test.at = at > 0 ? (uint64_t)at : 0;
        g_test.per_page = per > 0 ? (uint64_t)per : TEST_PAGE_FRAMES;
    }
    for (const char *m = cfg_get("MKW_MENU_TEST_MODS"); m && *m && g_test.n_mods < TEST_MODS;) {
        size_t n = strcspn(m, ";");
        if (n && n < sizeof g_test.mods[0]) snprintf(g_test.mods[g_test.n_mods++], sizeof g_test.mods[0], "%.*s", (int)n, m);
        m += n;
        if (*m == ';') m++;
    }
    const char *s = cfg_get("MKW_MENU_TEST_SET");
    while (s && *s) {   // groups "<frame>:<key>=<value>,..." separated by ';'
        char *end;
        unsigned long long f = strtoull(s, &end, 10);
        if (*end != ':') break;
        s = end + 1;
        while (*s && *s != ';' && g_test.n_sets < TEST_SETS) {
            size_t n = strcspn(s, ",;");
            const char *eq = (const char *)memchr(s, '=', n);
            if (eq) {
                TestSet &t = g_test.sets[g_test.n_sets++];
                t.frame = f;
                int kn = (int)(eq - s), vn = (int)(s + n - eq - 1);
                snprintf(t.key, sizeof t.key, "%s%.*s", strncmp(s, "MKW_", 4) ? "MKW_" : "", kn, s);
                snprintf(t.value, sizeof t.value, "%.*s", vn, eq + 1);
            }
            s += n;
            if (*s == ',') s++;
        }
        while (*s && *s != ';') s++;
        if (*s == ';') s++;
    }
    if (g_test.at || g_test.n_sets)
        rt_log("menu: test hook: open at frame %llu, %llu frames per page, %d settings changes",
               (unsigned long long)g_test.at, (unsigned long long)g_test.per_page, g_test.n_sets);
}

static void test_apply_sets(uint64_t frame) {
    for (; g_test.next_set < g_test.n_sets && g_test.sets[g_test.next_set].frame <= frame; g_test.next_set++) {
        const TestSet &t = g_test.sets[g_test.next_set];
        rt_log("menu: test hook: frame %llu: %s=%s", (unsigned long long)frame, t.key, t.value);
        if (!strcmp(t.key, "MKW_SAVE")) rt_log("menu: test hook: cfg_save %s", cfg_save() ? "wrote" : "failed");
        else cfg_set(t.key, t.value);
    }
}


static int g_save_pending;   // a changed setting still waits for its write to mkw.ini (opt_save_tick)

// ---- the performance overlay (MKW_PERF_OVERLAY), in the top right corner. "fps": the frame rate over the presents of
// the last half second; with frame generation on (MKW_FRAMEGEN), the game's frames and the presents, "60/240 fps" as
// Lossless Scaling shows them. "full": a panel of perfmon.c's numbers, in the style of SavageWindRecomp's perf_overlay_draw
// (menu.mm): the machine's load and temperatures, the frame rate and frame times with a graph, the render thread's waits.
// "compact" (perf_hud.h): a small panel of the frame rate and its lows, a graph of the last 120 game frame times
// against the rate the game aims at, the picture's lines and the PS5's free direct memory; drawn here only, from the
// present thread's clock: perfmon sees it as off (no sampling thread, nothing on the render thread).
// Off, it costs a cfg_version load per present.
static unsigned g_perf_ver = ~0u;
static int g_perf_mode;                  // PERF_MODE_*: 0 off, 1 fps, 2 full, 3 compact
static uint64_t g_perf_last_ns, g_perf_win_ns, g_perf_max_ns;
static int g_perf_frames, g_perf_game;   // presents and game frames in the window
static uint64_t g_perf_last_frame;
static uint64_t g_perf_game_ns;          // when the last game frame was presented: the lows count game frames
static char g_perf_text[96];
static float g_perf_game_fps, g_perf_shown_fps;   // the last window's rates, for the full panel too

// compact's state: the graph's ring (every present) and what the texts show, made twice a second with the window
extern "C" int frame_present_interval(void);   // core/boot/game.c
extern "C" int frame_dyn_interval(void);
extern "C" int frame_logic_hz(void);
static PerfHud g_hud;
static struct {
    char fps[16], ms[16], low1[16], low01[16], res[32], dmem[40];
    int fps_sev, low1_sev, low01_sev, dmem_sev;
    float target_ms;
} g_hud_text;

static int perf_mode_of(const char *s) { return perf_hud_mode_of(s); }

extern "C" void menu_perf_cycle(void) {
    if (cfg_from_env("MKW_PERF_OVERLAY")) return;
    cfg_set("MKW_PERF_OVERLAY", perf_hud_mode_next(cfg_value("MKW_PERF_OVERLAY")));
    cfg_save_request(400);
}

// The frame time the game aims at now: the pacer's interval under MKW_DYN_FPS, else the game's last present interval.
static float perf_target_ms(void) {
    int iv = frame_dyn_interval();
    return perf_hud_target_ms(iv > 0 ? iv : frame_present_interval(), frame_logic_hz());
}

// compact's texts, twice a second (perf_tick's window): game/shown rates, the frame time, the lows, the lines, memory.
static void perf_hud_texts(const MenuTarget *t, double game_fps, double shown_fps, bool fg) {
    float target = perf_target_ms();
    g_hud_text.target_ms = target;
    if (fg) snprintf(g_hud_text.fps, sizeof g_hud_text.fps, "%.0f/%.0f", game_fps, shown_fps);
    else snprintf(g_hud_text.fps, sizeof g_hud_text.fps, "%.0f", shown_fps);
    float ms = game_fps > 0 ? (float)(1000.0 / game_fps) : 0;
    snprintf(g_hud_text.ms, sizeof g_hud_text.ms, "%.1f ms", ms);
    g_hud_text.fps_sev = perf_hud_sev_ms(ms, target);
    float l1, l01;
    if (perf_lows_fps(&l1, &l01)) {
        snprintf(g_hud_text.low1, sizeof g_hud_text.low1, "1%% %.0f", l1);
        snprintf(g_hud_text.low01, sizeof g_hud_text.low01, "0.1%% %.0f", l01);
        g_hud_text.low1_sev = perf_hud_sev_fps(l1, target), g_hud_text.low01_sev = perf_hud_sev_fps(l01, target);
    } else {
        g_hud_text.low1[0] = g_hud_text.low01[0] = 0;
    }
    const char *fr = cfg_get("MKW_FIXED_RES");
    char res[16];
    perf_hud_res_label(res, sizeof res, t->image_h > 0 ? t->image_h : (int)t->height, fr && strcmp(fr, "0"));
    snprintf(g_hud_text.res, sizeof g_hud_text.res, "%s  %.0f fps", res, target > 0 ? 1000.0f / target : 0.0f);
    // the PS5's free direct memory: what the headroom thread read last (plat_mem_dmem_watch), atomic loads only
    uint64_t fre, lg, at;
    g_hud_text.dmem[0] = 0;
    if (plat_mem_dmem_last(&fre, &lg, &at) && plat_now_ns() - at < 5000000000ull) {
        int64_t fm = fre == UINT64_MAX ? -1 : (int64_t)(fre >> 20), lm = (int64_t)(lg >> 20);
        if (fm >= 0) snprintf(g_hud_text.dmem, sizeof g_hud_text.dmem, "DMEM %lld  MAX %lld", (long long)fm, (long long)lm);
        else snprintf(g_hud_text.dmem, sizeof g_hud_text.dmem, "MAX %lld", (long long)lm);
        g_hud_text.dmem_sev = perf_hud_sev_dmem(fm, lm);
    }
}

// The device the game renders on, for perfmon's GPU counters (by LUID), NVML (by name) and ADL (by PCI bus, else
// name); once, before full mode.
static void perf_gpu_once(const MenuTarget *t) {
    static bool done;
    if (done) return;
    done = true;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *ep);
    bool has_bus = false;
    if (ep && vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, ep) >= 0)
        for (uint32_t i = 0; i < ne && !has_bus; i++) has_bus = !strcmp(ep[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
    free(ep);
    VkPhysicalDevicePCIBusInfoPropertiesEXT bus = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, has_bus ? &bus : nullptr};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    vkGetPhysicalDeviceProperties2(t->phys, &p2);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(t->phys, &mp);
    uint64_t vram = 0;
    for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
        if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram += mp.memoryHeaps[h].size;
    perfmon_set_gpu(p2.properties.deviceName, id.deviceLUIDValid ? id.deviceLUID : NULL, has_bus ? (int)bus.pciBus : -1,
                    (float)(vram >> 20));
}

static void perf_tick(uint64_t now, uint64_t frame, const MenuTarget *t) {
    if (cfg_version() != g_perf_ver) {
        g_perf_ver = cfg_version();
        int m = perf_mode_of(cfg_value("MKW_PERF_OVERLAY"));
        if (m != g_perf_mode) {
            g_perf_last_ns = 0, g_perf_text[0] = 0;
            g_perf_game_ns = 0, perf_lows_reset();
            perf_hud_reset(&g_hud);
            g_hud_text.fps[0] = 0;
            if (m == PERF_MODE_FULL) perf_gpu_once(t);
            perfmon_mode(perf_hud_perfmon_mode(m));   // compact: off for perfmon
            plat_mem_dmem_watch(m == PERF_MODE_COMPACT);
        }
        g_perf_mode = m;
    }
    // full counts the window too: its rate is the game's frames, and with frame generation the panel shows both
    if (!g_perf_mode) return;
    uint64_t d = now - g_perf_last_ns;
    bool game = frame != g_perf_last_frame;   // (each present of frame generation's made frames has the same number)
    g_perf_last_frame = frame;
    if (g_perf_mode == PERF_MODE_COMPACT) perf_hud_present(&g_hud, now, game);
    if (!g_perf_last_ns || d > 2000000000ull) {   // first frame, or a stall the window should not average in
        g_perf_win_ns = g_perf_max_ns = 0;
        g_perf_frames = g_perf_game = 0;
        g_perf_game_ns = 0;
    } else {
        if (game) {
            if (g_perf_game_ns) perf_lows_add(now - g_perf_game_ns);
            g_perf_game_ns = now;
        }
        g_perf_win_ns += d;
        g_perf_frames++;
        g_perf_game += game;
        if (d > g_perf_max_ns) g_perf_max_ns = d;
        if (g_perf_win_ns >= 500000000ull) {
            double s = 1e9 / (double)g_perf_win_ns;
            g_perf_game_fps = (float)(g_perf_game * s), g_perf_shown_fps = (float)(g_perf_frames * s);
            if (g_perf_mode == PERF_MODE_COMPACT)
                perf_hud_texts(t, g_perf_game * s, g_perf_frames * s, strcmp(cfg_value("MKW_FRAMEGEN"), "off") != 0);
            if (strcmp(cfg_value("MKW_FRAMEGEN"), "off"))
                snprintf(g_perf_text, sizeof g_perf_text, menu_text(UI_PERF_LINE_FPS_FG), g_perf_game * s, g_perf_frames * s);
            else
                snprintf(g_perf_text, sizeof g_perf_text, menu_text(UI_PERF_LINE_FPS), g_perf_frames * s);
            float l1, l01;   // the game frames' lows, with frame generation too ("1% 41  0.1% 28")
            size_t len = strlen(g_perf_text);
            if (perf_lows_fps(&l1, &l01))
                snprintf(g_perf_text + len, sizeof g_perf_text - len, "  1%% %.0f  0.1%% %.0f", l1, l01);
            g_perf_win_ns = g_perf_max_ns = 0;
            g_perf_frames = g_perf_game = 0;
        }
    }
    g_perf_last_ns = now;
}

// The panel keeps its width while the numbers change: every column is as wide as the widest text it can show, measured
// on samples of 8s (Roboto's digits share one width), and the numbers are right-aligned in it.
struct PerfCol { UiTextId fmt; float sample; };

static float perf_text_w(UiTextId fmt, float v) {
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    return ImGui::CalcTextSize(b).x;
}

// A fixed column as wide as the widest of the formats (with their samples) and labels given.
static void perf_column(const char *id, const PerfCol *cols, int n, const UiTextId *labels = nullptr, int nl = 0) {
    float w = ImGui::CalcTextSize(menu_text(UI_MENU_OV_NONE)).x;
    for (int i = 0; i < n; i++) w = fmaxf(w, perf_text_w(cols[i].fmt, cols[i].sample));
    for (int i = 0; i < nl; i++) w = fmaxf(w, ImGui::CalcTextSize(menu_text(labels[i])).x);
    ImGui::TableSetupColumn(id, ImGuiTableColumnFlags_WidthFixed, w);
}

static void perf_right(const char *s, bool dim) {
    float pad = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(s).x;
    if (pad > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
    if (dim) ImGui::TextDisabled("%s", s);
    else ImGui::TextUnformatted(s);
}

// One cell of the full panel's table: fmt (a catalog format, one number) with v, or "-" when the machine gives none.
static void perf_cell(UiTextId fmt, float v) {
    ImGui::TableNextColumn();
    if (v < 0) return perf_right(menu_text(UI_MENU_OV_NONE), true);
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    perf_right(b, false);
}

static void perf_label(UiTextId label, const ImVec4 &c) {
    ImGui::TableNextColumn();
    ImGui::TextColored(c, "%s", menu_text(label));
}

static float perf_gb(float mb) { return mb < 0 ? -1 : mb / 1024; }

// The picture lines: the window, the game image the present shows, the resolution the game renders at inside it (the
// MKW_RESOLUTION applied at start, sdk/fs/romfs_res.c: the scene at those lines, 16:9), how the present scales the image to
// the window (gfx_present.c, the last present) and the presentation mode in use.
static void perf_picture(const MenuTarget *t, const ImVec4 &c) {
    enum { N = 5 };
    char v[N][64];
    snprintf(v[0], sizeof v[0], menu_text(UI_MENU_OV_FMT_SIZE), t->width, t->height);
    snprintf(v[1], sizeof v[1], menu_text(UI_MENU_OV_FMT_SIZE), (unsigned)t->image_w, (unsigned)t->image_h);
    int lines = romfs_resolution_lines();
    if (lines > 0) snprintf(v[2], sizeof v[2], menu_text(UI_MENU_OV_FMT_SIZE), (unsigned)(lines * 16 / 9), (unsigned)lines);
    else snprintf(v[2], sizeof v[2], "%s", menu_text(lines ? UI_MENU_OV_NONE : UI_MENU_RESOLUTION_ORIGINAL));
    if (t->scaler == 2) {
        int s = cfg_int("MKW_SHARPNESS");
        snprintf(v[3], sizeof v[3], menu_text(UI_MENU_OV_FMT_FSR), s < 0 ? 0 : s > 100 ? 100 : s);
    } else {
        snprintf(v[3], sizeof v[3], "%s", menu_text(t->scaler ? UI_MENU_OV_SCALE_BILINEAR : UI_MENU_OV_SCALE_NONE));
    }
    const char *pm = settings_present_name(gfx_window_present_mode());
    snprintf(v[4], sizeof v[4], "%s", pm ? pm : menu_text(UI_MENU_OV_NONE));
    static const UiTextId labels[N] = {UI_MENU_OV_WINDOW, UI_MENU_OV_OUTPUT, UI_MENU_OV_INTERNAL, UI_MENU_OV_SCALING,
                                       UI_MENU_OV_PRESENT};
    if (!ImGui::BeginTable("##perfp", 2, ImGuiTableFlags_SizingFixedFit)) return;
    float vw = 0;
    for (auto &s : v) vw = fmaxf(vw, ImGui::CalcTextSize(s).x);
    ImGui::TableSetupColumn("##p0", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("##p1", ImGuiTableColumnFlags_WidthFixed, vw);
    for (int i = 0; i < N; i++) {
        perf_label(labels[i], c);
        ImGui::TableNextColumn();
        perf_right(v[i], false);
    }
    ImGui::EndTable();
}

static void perf_full_draw(const MenuTarget *t, float scale) {
    float w = (float)t->width;
    PerfStats s;
    perfmon_snapshot(&s);
    ImGui::SetNextWindowPos(ImVec2(w - 12 * scale, 12 * scale), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##perf", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    // under the menu while it is open (the settings stay readable), else over everything
    if (g_open.load(std::memory_order_relaxed)) ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
    else ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::SetWindowFontScale(0.72f);
    const ImVec4 gpu_c(0.55f, 0.83f, 0.31f, 1), cpu_c(0.18f, 0.59f, 0.80f, 1), ram_c(0.80f, 0.45f, 0.70f, 1),
        fps_c(0.95f, 0.95f, 0.95f, 1), wait_c(0.93f, 0.76f, 0.33f, 1), pic_c(0.62f, 0.70f, 0.95f, 1);
    if (ImGui::BeginTable("##perft", 4, ImGuiTableFlags_SizingFixedFit)) {
        static const PerfCol c0[] = {{UI_MENU_OV_FPS, 888}};
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_PCT, 100}, {UI_MENU_OV_FMT_GB, 888.8f}, {UI_MENU_OV_FRAME_MS, 888.8f}};
        static const PerfCol c2[] = {{UI_MENU_OV_FMT_TEMP, 188}, {UI_MENU_OV_FMT_GB_OF, 888.8f}, {UI_MENU_OV_MAX_MS, 8888.8f}};
        static const PerfCol c3[] = {{UI_MENU_OV_FMT_POWER, 888}, {UI_MENU_OV_FMT_MHZ, 8888}, {UI_MENU_OV_GAME_PCT, 100},
                                     {UI_MENU_OV_GAME_GB, 888.8f}};
        // (the frame-generation line's format is as wide as its widest text: "%.0f/%.0f fps" against "888/888 fps")
        static const UiTextId labels0[] = {UI_MENU_OV_GPU, UI_MENU_OV_VRAM, UI_MENU_OV_CPU, UI_MENU_OV_RAM,
                                           UI_PERF_LINE_FPS_FG};
        bool fg = strcmp(cfg_value("MKW_FRAMEGEN"), "off") && g_perf_shown_fps > 0;
        perf_column("##c0", c0, 1, labels0, fg ? 5 : 4);
        perf_column("##c1", c1, 3);
        perf_column("##c2", c2, 3);
        perf_column("##c3", c3, 4);
        perf_label(UI_MENU_OV_GPU, gpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.gpu_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.gpu_temp_c);
        perf_cell(UI_MENU_OV_FMT_POWER, s.gpu_power_w);
        perf_label(UI_MENU_OV_VRAM, gpu_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.vram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.vram_total_mb));
        perf_cell(UI_MENU_OV_FMT_MHZ, s.gpu_clock_mhz);
        perf_label(UI_MENU_OV_CPU, cpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.cpu_total_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.cpu_temp_c);
        perf_cell(UI_MENU_OV_GAME_PCT, s.cpu_game_pct);
        perf_label(UI_MENU_OV_RAM, ram_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.ram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.ram_total_mb));
        perf_cell(UI_MENU_OV_GAME_GB, perf_gb(s.ram_game_mb));
        ImGui::TableNextColumn();   // the frame row: no label, the rate in its place
        char b[64];
        // with frame generation, "20/40 fps": the game's frames and what reaches the screen (s.fps counts only the
        // game's, so 2x at 20 read "20 FPS" with 40 on screen, 15/11/2026)
        if (fg) snprintf(b, sizeof b, menu_text(UI_PERF_LINE_FPS_FG), g_perf_game_fps, g_perf_shown_fps);
        else snprintf(b, sizeof b, menu_text(UI_MENU_OV_FPS), s.fps);
        ImGui::TextColored(fps_c, "%s", b);
        perf_cell(UI_MENU_OV_FRAME_MS, s.frame_ms_avg);
        perf_cell(UI_MENU_OV_MAX_MS, s.frame_ms_max);
        ImGui::EndTable();
    }
    float top = s.frame_ms_max > 50 ? s.frame_ms_max : 50;
    // as wide as the panel the tables size; the plot does not count toward that width, so the panel can still shrink
    ImGuiWindow *win = ImGui::GetCurrentWindow();
    float max_x = win->DC.CursorMaxPos.x;
    ImGui::PlotLines("##ft", s.frame_ms, PERF_HISTORY, 0, nullptr, 0, top, ImVec2(-FLT_MIN, 48 * scale));
    win->DC.CursorMaxPos.x = max_x;
    // per frame, averaged over the last half second; the labels' column stretches, so the numbers end at the panel's
    // right edge, and the table still asks for no more than its widest label and number
    if (ImGui::BeginTable("##perfw", 2, ImGuiTableFlags_SizingFixedFit)) {
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_MS, 888.88f}, {UI_MENU_OV_PER_FRAME, 888.8f}, {UI_MENU_OV_PER_MIN, 8888}};
        ImGui::TableSetupColumn("##w0", ImGuiTableColumnFlags_WidthStretch);
        perf_column("##w1", c1, 3);
        perf_label(UI_MENU_OV_REPLAY, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.replay_ms);
        perf_label(UI_MENU_OV_GPU_TIME, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.gpu_ms);
        perf_label(UI_MENU_OV_PIPE_WAIT, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.pipe_wait_ms);
        perf_label(UI_MENU_OV_TEX_UPLOADS, wait_c);
        perf_cell(UI_MENU_OV_PER_FRAME, s.tex_uploads);
        perf_label(UI_MENU_OV_MAIN_CPU, cpu_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.main_cpu_ms);
        perf_label(UI_MENU_OV_RENDER_CPU, cpu_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.render_cpu_ms);
        perf_label(UI_MENU_OV_SLOW, fps_c);
        perf_cell(UI_MENU_OV_PER_MIN, (float)s.slow_frames_min);
        ImGui::EndTable();
    }
    perf_picture(t, pic_c);
    if (s.gpu_name[0]) ImGui::TextDisabled("%s", s.gpu_name);
    if (s.cpu_name[0]) ImGui::TextDisabled("%s", s.cpu_name);
    ImGui::End();
}

// compact: a rounded panel in the top right corner, where the game's HUD leaves room (the lap counter and the map are
// in the other corners at 16:9): the rate in large digits with the frame time and lows beside it, the graph of the last
// 120 game frames with guides at 16.7 and 33.3 ms and the frames past the target in amber or red, then the picture's
// lines (FIX or DYN, MKW_FIXED_RES) and the target rate, and on the PS5 the free direct memory. Draw-list calls only.
static ImU32 perf_sev_col(int sev, int alpha = 255) {
    return sev == PERF_SEV_BAD ? IM_COL32(255, 92, 80, alpha) : sev == PERF_SEV_WARN ? IM_COL32(255, 196, 64, alpha)
                                                               : IM_COL32(110, 220, 150, alpha);
}

static void perf_compact_draw(const MenuTarget *t, float scale) {
    if (!g_hud_text.fps[0]) return;
    ImDrawList *dl = g_open.load(std::memory_order_relaxed) ? ImGui::GetBackgroundDrawList() : ImGui::GetForegroundDrawList();
    ImFont *small = ImGui::GetFont(), *big = pit_heading_font();
    float fs = ImGui::GetFontSize() * 0.8f, bs = 46 * scale;   // 21 and 46 px at 1080 lines
    if (!big) big = small;
    const ImU32 text = IM_COL32(245, 240, 225, 240), dim = IM_COL32(158, 163, 148, 230);
    float pad = 10 * scale, gap = 6 * scale, w = 300 * scale, graph_h = 44 * scale;
    ImVec2 fps_sz = big->CalcTextSizeA(bs, FLT_MAX, 0, g_hud_text.fps);
    float row1 = fmaxf(fps_sz.y, fs * 2.1f);
    float row3 = fs * (g_hud_text.dmem[0] ? 2.1f : 1.0f);
    float h = pad * 2 + row1 + gap + graph_h + gap + row3;
    ImVec2 p0((float)t->width - 16 * scale - w, 16 * scale), p1(p0.x + w, p0.y + h);
    dl->AddRectFilled(p0, p1, IM_COL32(10, 18, 15, 190), 12 * scale);
    dl->AddRect(p0, p1, IM_COL32(54, 128, 87, 170), 12 * scale, 0, fmaxf(1.0f, 1.5f * scale));
    float x = p0.x + pad, y = p0.y + pad, xr = p1.x - pad;
    // row 1: the rate, and on the right the frame time over the lows
    dl->AddText(big, bs, ImVec2(x, y + (row1 - fps_sz.y) * 0.5f), perf_sev_col(g_hud_text.fps_sev), g_hud_text.fps);
    dl->AddText(small, fs, ImVec2(x + fps_sz.x + 4 * scale, y + row1 * 0.5f + fps_sz.y * 0.5f - fs * 1.25f), dim, "FPS");
    ImVec2 ms_sz = small->CalcTextSizeA(fs, FLT_MAX, 0, g_hud_text.ms);
    dl->AddText(small, fs, ImVec2(xr - ms_sz.x, y), text, g_hud_text.ms);
    if (g_hud_text.low1[0]) {
        ImVec2 a = small->CalcTextSizeA(fs, FLT_MAX, 0, g_hud_text.low01);
        ImVec2 b = small->CalcTextSizeA(fs, FLT_MAX, 0, g_hud_text.low1);
        float ly = y + fs * 1.1f;
        dl->AddText(small, fs, ImVec2(xr - a.x, ly), perf_sev_col(g_hud_text.low01_sev), g_hud_text.low01);
        dl->AddText(small, fs, ImVec2(xr - a.x - 10 * scale - b.x, ly), perf_sev_col(g_hud_text.low1_sev), g_hud_text.low1);
    }
    y += row1 + gap;
    // row 2: the graph, 0 at the bottom, perf_hud_top_ms at the top; a bar per frame past the target
    float target = g_hud_text.target_ms > 0 ? g_hud_text.target_ms : 1000.0f / 60;
    float top = perf_hud_top_ms(target), gy0 = y, gy1 = y + graph_h;
    dl->AddRectFilled(ImVec2(x, gy0), ImVec2(xr, gy1), IM_COL32(0, 0, 0, 90), 4 * scale);
    static const float guides[] = {1000.0f / 60, 1000.0f / 30};
    for (float g : guides) {
        float gy = gy1 - perf_hud_norm(g, top) * graph_h;
        dl->AddLine(ImVec2(x, gy), ImVec2(xr, gy), IM_COL32(200, 200, 190, 55), fmaxf(1.0f, scale));
    }
    int n = g_hud.count;
    if (n > 1) {
        float step = (xr - x) / (float)(PERF_HUD_N - 1), x0 = xr - step * (float)(n - 1);
        ImVec2 pts[PERF_HUD_N];
        for (int i = 0; i < n; i++) {
            float ms = perf_hud_at(&g_hud, i), px = x0 + step * (float)i;
            pts[i] = ImVec2(px, gy1 - perf_hud_norm(ms, top) * graph_h);
            int sev = perf_hud_sev_ms(ms, target);
            if (sev != PERF_SEV_GOOD)
                dl->AddRectFilled(ImVec2(px - step * 0.5f, pts[i].y), ImVec2(px + step * 0.5f, gy1), perf_sev_col(sev, 150));
        }
        dl->AddPolyline(pts, n, IM_COL32(110, 220, 150, 235), 0, fmaxf(1.0f, 1.6f * scale));
    }
    y = gy1 + gap;
    // row 3: lines and target rate; the PS5's free direct memory under them
    dl->AddText(small, fs, ImVec2(x, y), dim, g_hud_text.res);
    if (g_hud_text.dmem[0])
        dl->AddText(small, fs, ImVec2(x, y + fs * 1.1f), perf_sev_col(g_hud_text.dmem_sev), g_hud_text.dmem);
}

static void perf_draw(const MenuTarget *t, float scale) {
    if (g_perf_mode == PERF_MODE_FULL) return perf_full_draw(t, scale);
    if (g_perf_mode == PERF_MODE_COMPACT) return perf_compact_draw(t, scale);
    float w = (float)t->width;
    if (!g_perf_mode || !g_perf_text[0]) return;
    // with the menu open: under its window, over the dimming layout_menu drew before
    ImDrawList *dl = g_open.load(std::memory_order_relaxed) ? ImGui::GetBackgroundDrawList() : ImGui::GetForegroundDrawList();
    ImVec2 sz = ImGui::CalcTextSize(g_perf_text);
    float pad = 6 * scale;
    ImVec2 p(w - 12 * scale - sz.x - pad * 2, 12 * scale);   // the top right corner: the game's HUD leaves it empty
    dl->AddRectFilled(p, ImVec2(p.x + sz.x + pad * 2, p.y + sz.y + pad * 2), IM_COL32(0, 0, 0, 150), 4 * scale);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), IM_COL32(255, 255, 255, 235), g_perf_text);
}

extern "C" int menu_overlay_frame(uint64_t frame, const MenuTarget *t, const char **shot) {
    *shot = NULL;
    if (!g_test.parsed) test_parse();
    if (g_test.next_set < g_test.n_sets && frame >= g_test.sets[g_test.next_set].frame) test_apply_sets(frame);
    perf_tick(plat_now_ns(), frame, t);
    text_entry_test(frame);
    classic_poll();   // MKW_CLASSIC_GP or _VS changed: the cups and routes in the game's memory (core/hacks/classic.c)
    MenuPlaceholderDraw placeholder = g_placeholder_fn.load(std::memory_order_acquire);
    void *placeholder_ctx = g_placeholder_ctx;
    bool open = g_open.load(std::memory_order_relaxed);
    // the mods' pages (pit_mods.cpp): a page one asked to show or a question opens the menu on it; toasts and fault
    // notices go to the notice line, menu open or not
    if (pit_mods_tick() && !open && !placeholder && !g_failed_flag()) {
        set_open(1);
        open = true;
    }
    if (!open && !placeholder) {
        if (g_save_pending) g_save_pending = opt_save_tick(1);   // closed: the last change goes to mkw.ini now
        if (g_test.at && !g_test.opened && frame >= g_test.at) {
            g_test.opened = frame;
            g_test.page = 0;
            set_open(1);
            open = true;
        } else if (!g_perf_mode && !menu_notice_shown() && !text_entry_up() && !plugins_overlay_wanted()) {
            return 0;
        }
    }
    if (g_failed_flag() && !placeholder) {
        set_open(0);
        return 0;
    }
    uint64_t t0 = plat_now_ns();
    if (!g_ctx_ok) make_context();
    float scale = menu_look_scale(t->height);
    if (!vk_up(t) || ((g_font_scale != scale || menu_look_fonts_stale()) && !fonts_up(scale))) {
        rt_log("menu: Dear ImGui Vulkan back end set-up failed; the menu stays closed");
        g_failed.store(1);
        set_open(0);
        return 0;
    }
    if (g_style_scale != scale) {
        ImGui::GetStyle() = g_base_style;
        ImGui::GetStyle().ScaleAllSizes(scale);
        g_style_scale = scale;
    }
    if (open) settings_list_gpus(t->instance);
    ImGuiIO &io = ImGui::GetIO();
    int reset = g_reset.exchange(0);
    if (reset) {
        io.ClearInputKeys();
        io.ClearInputMouse();
        g_last_ns = 0;
        pit_open();
    }
    io.DisplaySize = ImVec2((float)t->width, (float)t->height);
    double dt = g_last_ns ? (t0 - g_last_ns) / 1e9 : 1 / 60.0;
    io.DeltaTime = (float)(dt < 1e-4 ? 1e-4 : dt > 0.1 ? 0.1 : dt);
    g_last_ns = t0;
    InputMenuPad pad = {};
    // upstream's number pad (text_entry.cpp) navigates with ImGui's gamepad keys: while it is up, pad_events feeds them
    bool entry = text_entry_up();
    int entry_new = text_entry_opened();   // what was held or queued before the pad went up does not press its keys
    if (entry_new && !reset) {
        io.ClearInputKeys();
        io.ClearInputMouse();
    }
    if (entry && !open && g_test.page < 0) {
        drain_events(io);
        pad_events(io, reset || entry_new);
    }
    if (reset || g_test.page >= 0) {
        plat_mutex_lock(&ev_lock);
        ev_n = 0;
        plat_mutex_unlock(&ev_lock);
    }
    if (open && g_test.page < 0) {
        if (!reset) drain_events(io);
        input_menu_pad(&pad);
    }
    ImGui_ImplVulkan_NewFrame();
    ui_id_check("in-game menu");
    ImGui::NewFrame();
    plugins_overlay_draw((float)t->width, (float)t->height, scale);
    if (placeholder) {
        placeholder((float)t->width, (float)t->height, placeholder_ctx);
    } else if (open) {
        PitResult result = pit_frame((float)t->width, (float)t->height, pad, test_pit_page());
        if (result == PitResult::Resume) set_open(0);
        else if (result == PitResult::Quit) {
            opt_save_tick(1);
            gfx_window_request_close();
        }
    } else {
        perf_draw(t, scale);
    }
    menu_notice_draw((float)t->width, scale);
    text_entry_draw((float)t->width, (float)t->height, scale);
    ImGui::Render();
    if (open) g_save_pending = opt_save_tick(0);
    g_cost_ns += plat_now_ns() - t0;
    if (g_test.page >= 0 && frame >= g_test.opened + g_test.per_page * (uint64_t)(g_test.page + 1)) {
        static char path[512];   // save this category, then advance or close
        const char *dir = cfg_get("MKW_MENU_TEST_DIR");
        snprintf(path, sizeof path, "%s/menu-test-%llu-%d.png", dir ? dir : ".", (unsigned long long)frame, g_test.page);
        *shot = path;
        if (++g_test.page == test_pages()) {
            g_test.page = -1;
            set_open(0);   // the next frame lays out nothing
        }
    }
    return ImGui::GetDrawData()->TotalVtxCount > 0;
}

extern "C" void menu_overlay_draw(VkCommandBuffer cb) {
    uint64_t t0 = plat_now_ns();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    g_cost_ns += plat_now_ns() - t0;
    if (++g_cost_frames == 600) {
        rt_log("menu: %.3f ms CPU per open frame (layout and recording, mean of 600)", g_cost_ns / 600 / 1e6);
        g_cost_ns = g_cost_frames = 0;
    }
}
