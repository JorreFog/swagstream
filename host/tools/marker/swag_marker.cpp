// swag-marker: fullscreen latency marker for head-to-head stream tests (docs/design/COMPARISON.md).
//
//   swag-marker [--output HDMI-A-1 | --display N] [--csv FILE] [--region FRAC] [--seconds S] [--list]
//
// Renders continuously in Vulkan MAILBOX mode on one output: black with a small moving bar, and a white centre
// region (FRAC of width and height, default 0.5) while any gamepad's A / BTN_SOUTH is held. Gamepads are read
// straight from evdev (every readable /dev/input/event* with BTN_SOUTH, hot-plugged via inotify), so the same
// app answers swagstream's and Vibepollo's virtual pads alike. Kernel event times are CLOCK_MONOTONIC.
// CSV per state change: device, value, evdev time, CPU time of the first present showing the new state.
// MAILBOX frames are rendered at up to --max-fps (default 1000): the newest frame at any vblank is <= 1 ms old.
// Esc / window close quits.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include "../../session/kwin_json.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// ------------------------------------------------------------------ input
struct Change {
    std::string dev;
    int value = 0;      // 1 press, 0 release
    int64_t ev_ns = 0;  // kernel event time
};

struct Input {
    std::atomic<int> held{0};  // number of pads currently holding A
    std::mutex mu;
    std::deque<Change> pending;  // changes not yet shown
    std::map<int, std::string> names;
    std::map<std::string, int> open_paths;  // path -> fd (inotify reports CREATE and ATTRIB for one node)
    std::map<int, bool> down;
    int ep = -1, ino = -1;
    std::atomic<bool> run{true};
    std::thread th;

    static bool has_btn_south(int fd) {
        unsigned long bits[(KEY_MAX + 1) / (8 * sizeof(long)) + 1] = {};
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0) return false;
        return bits[BTN_SOUTH / (8 * sizeof(long))] & (1UL << (BTN_SOUTH % (8 * sizeof(long))));
    }
    void try_open(const std::string& path) {
        {
            std::lock_guard<std::mutex> l(mu);
            if (open_paths.count(path)) return;
        }
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return;  // not readable for this user (no uaccess) or gone
        if (!has_btn_south(fd)) {
            close(fd);
            return;
        }
        int clk = CLOCK_MONOTONIC;
        ioctl(fd, EVIOCSCLOCKID, &clk);
        char name[128] = "?";
        ioctl(fd, EVIOCGNAME(sizeof name), name);
        epoll_event e{};
        e.events = EPOLLIN;
        e.data.fd = fd;
        epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
        std::lock_guard<std::mutex> l(mu);
        names[fd] = name;
        open_paths[path] = fd;
        std::fprintf(stderr, "swag-marker: gamepad %s: %s\n", path.c_str(), name);
    }
    void start() {
        ep = epoll_create1(EPOLL_CLOEXEC);
        ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        inotify_add_watch(ino, "/dev/input", IN_CREATE | IN_ATTRIB);
        epoll_event e{};
        e.events = EPOLLIN;
        e.data.fd = ino;
        epoll_ctl(ep, EPOLL_CTL_ADD, ino, &e);
        if (DIR* d = opendir("/dev/input")) {
            while (dirent* de = readdir(d))
                if (!strncmp(de->d_name, "event", 5)) try_open(std::string("/dev/input/") + de->d_name);
            closedir(d);
        }
        th = std::thread([this] { loop(); });
    }
    void loop() {
        epoll_event evs[16];
        while (run) {
            int n = epoll_wait(ep, evs, 16, 100);
            for (int i = 0; i < n; i++) {
                int fd = evs[i].data.fd;
                if (fd == ino) {
                    alignas(inotify_event) char buf[4096];
                    ssize_t r = read(ino, buf, sizeof buf);
                    for (char* p = buf; r > 0 && p < buf + r;) {
                        auto* ie = reinterpret_cast<inotify_event*>(p);
                        if (ie->len && !strncmp(ie->name, "event", 5)) {
                            usleep(50000);  // let udev apply the ACL
                            try_open(std::string("/dev/input/") + ie->name);
                        }
                        p += sizeof(inotify_event) + ie->len;
                    }
                    continue;
                }
                input_event ev[64];
                ssize_t r = read(fd, ev, sizeof ev);
                if (r < 0 && errno != EAGAIN) {  // device removed
                    epoll_ctl(ep, EPOLL_CTL_DEL, fd, nullptr);
                    std::lock_guard<std::mutex> l(mu);
                    if (down[fd]) held--;
                    down.erase(fd);
                    std::fprintf(stderr, "swag-marker: gamepad gone: %s\n", names[fd].c_str());
                    names.erase(fd);
                    for (auto it = open_paths.begin(); it != open_paths.end(); ++it)
                        if (it->second == fd) {
                            open_paths.erase(it);
                            break;
                        }
                    close(fd);
                    continue;
                }
                for (ssize_t k = 0; k < r / ssize_t(sizeof(input_event)); k++) {
                    if (ev[k].type != EV_KEY || ev[k].code != BTN_SOUTH || ev[k].value == 2) continue;
                    std::lock_guard<std::mutex> l(mu);
                    bool v = ev[k].value != 0;
                    if (v == down[fd]) continue;
                    down[fd] = v;
                    held += v ? 1 : -1;
                    pending.push_back({names[fd], v ? 1 : 0,
                                       int64_t(ev[k].input_event_sec) * 1000000000 + int64_t(ev[k].input_event_usec) * 1000});
                }
            }
        }
    }
    void stop() {
        run = false;
        if (th.joinable()) th.join();
    }
};

// ------------------------------------------------------------------ vulkan
#define VK(x)                                                                    \
    do {                                                                         \
        VkResult r_ = (x);                                                       \
        if (r_ != VK_SUCCESS) {                                                  \
            std::fprintf(stderr, "swag-marker: %s = %d (line %d)\n", #x, r_, __LINE__); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

std::string kscreen_pos(const std::string& output, int* x, int* y) {
    FILE* f = popen("kscreen-doctor -j 2>/dev/null", "r");
    if (!f) return "no kscreen-doctor";
    std::string j;
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) j.append(b, n);
    pclose(f);
    swag::host::KwinOutput o = swag::host::parse_kwin_output(j, output);
    if (!o.found) return "output not found";
    if (!o.enabled) return "output disabled";
    // Return the position relative to the top-left of all enabled outputs (SDL normalises its desktop the same way).
    int mx = o.x, my = o.y;
    for (size_t p = j.find("\"name\""); p != std::string::npos; p = j.find("\"name\"", p + 6)) {
        size_t a = j.find('"', j.find(':', p) + 1), b = a == std::string::npos ? a : j.find('"', a + 1);
        if (b == std::string::npos) break;
        swag::host::KwinOutput other = swag::host::parse_kwin_output(j, j.substr(a + 1, b - a - 1));
        if (other.found && other.enabled) mx = std::min(mx, other.x), my = std::min(my, other.y);
    }
    *x = o.x - mx;
    *y = o.y - my;
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    std::string output = "HDMI-A-1", csv_path;
    int display_index = -1;
    double region = 0.5, seconds = 0, max_fps = 1000;
    bool list = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--output") output = next();
        else if (a == "--display") display_index = std::atoi(next());
        else if (a == "--csv") csv_path = next();
        else if (a == "--region") region = std::atof(next());
        else if (a == "--seconds") seconds = std::atof(next());
        else if (a == "--max-fps") max_fps = std::atof(next());
        else if (a == "--list") list = true;
        else {
            std::fprintf(stderr,
                         "usage: swag-marker [--output NAME | --display N] [--csv FILE] [--region FRAC] [--seconds S] [--max-fps N] "
                         "[--list]\n");
            return 2;
        }
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    int nd = 0;
    SDL_DisplayID* ds = SDL_GetDisplays(&nd);
    int kx = 0, ky = 0;
    std::string kerr = display_index < 0 ? kscreen_pos(output, &kx, &ky) : std::string();
    SDL_DisplayID chosen = 0;
    int sx = 1 << 30, sy = 1 << 30;  // SDL desktop top-left
    for (int i = 0; i < nd; i++) {
        SDL_Rect r;
        SDL_GetDisplayBounds(ds[i], &r);
        sx = std::min(sx, r.x), sy = std::min(sy, r.y);
    }
    for (int i = 0; i < nd; i++) {
        SDL_Rect r;
        SDL_GetDisplayBounds(ds[i], &r);
        const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(ds[i]);
        if (list)
            std::printf("display %d: %s at %d,%d %dx%d @ %.2f Hz\n", i, SDL_GetDisplayName(ds[i]), r.x, r.y, r.w, r.h,
                        m ? m->refresh_rate : 0.0f);
        if (display_index == i || (display_index < 0 && kerr.empty() && r.x - sx == kx && r.y - sy == ky)) chosen = ds[i];
    }
    if (list) return 0;
    if (!chosen) {
        std::fprintf(stderr, "swag-marker: no display for %s (%s); use --list / --display N\n", output.c_str(),
                     kerr.empty() ? "no SDL display at its position" : kerr.c_str());
        return 1;
    }
    SDL_Rect br;
    SDL_GetDisplayBounds(chosen, &br);
    // Wayland ignores window positions: pick the output through the fullscreen mode of the chosen display, and
    // refuse to render anywhere else (the other monitors are not ours to cover).
    SDL_PropertiesID wp = SDL_CreateProperties();
    SDL_SetStringProperty(wp, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "swag-marker");
    SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(chosen));
    SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(chosen));
    SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, br.w);
    SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, br.h);
    SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
    SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
    SDL_Window* win = SDL_CreateWindowWithProperties(wp);
    SDL_DestroyProperties(wp);
    if (!win) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(chosen);
    if (!dm || !SDL_SetWindowFullscreenMode(win, dm) || !SDL_SetWindowFullscreen(win, true)) {
        std::fprintf(stderr, "swag-marker: fullscreen on the display failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_ShowWindow(win);
    SDL_SyncWindow(win);
    for (int i = 0; i < 20 && SDL_GetDisplayForWindow(win) != chosen; i++) {
        SDL_PumpEvents();
        SDL_Delay(50);
    }
    if (SDL_GetDisplayForWindow(win) != chosen) {
        std::fprintf(stderr, "swag-marker: the compositor put the window on another display; quitting\n");
        return 1;
    }
    SDL_HideCursor();

    // ---- Vulkan instance / device
    Uint32 next_ext = 0;
    const char* const* sdl_ext = SDL_Vulkan_GetInstanceExtensions(&next_ext);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "swag-marker";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = next_ext;
    ici.ppEnabledExtensionNames = sdl_ext;
    VkInstance inst;
    VK(vkCreateInstance(&ici, nullptr, &inst));
    VkSurfaceKHR surf;
    if (!SDL_Vulkan_CreateSurface(win, inst, nullptr, &surf)) {
        std::fprintf(stderr, "SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return 1;
    }
    uint32_t npd = 0;
    vkEnumeratePhysicalDevices(inst, &npd, nullptr);
    std::vector<VkPhysicalDevice> pds(npd);
    vkEnumeratePhysicalDevices(inst, &npd, pds.data());
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t qf = 0;
    for (auto p : pds) {
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(p, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qs(nq);
        vkGetPhysicalDeviceQueueFamilyProperties(p, &nq, qs.data());
        for (uint32_t i = 0; i < nq && pd == VK_NULL_HANDLE; i++) {
            VkBool32 pres = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(p, i, surf, &pres);
            if ((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) pd = p, qf = i;
        }
    }
    if (pd == VK_NULL_HANDLE) {
        std::fprintf(stderr, "swag-marker: no GPU can present to this surface\n");
        return 1;
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f13;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dext;
    VkDevice dev;
    VK(vkCreateDevice(pd, &dci, nullptr, &dev));
    VkQueue q;
    vkGetDeviceQueue(dev, qf, 0, &q);

    // ---- swapchain (MAILBOX)
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
    uint32_t npm = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &npm, nullptr);
    std::vector<VkPresentModeKHR> pms(npm);
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &npm, pms.data());
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    for (auto m : pms)
        if (m == VK_PRESENT_MODE_MAILBOX_KHR) pm = m;
    if (pm != VK_PRESENT_MODE_MAILBOX_KHR) std::fprintf(stderr, "swag-marker: WARNING no MAILBOX, using FIFO\n");
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(nf);
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, fmts.data());
    VkSurfaceFormatKHR fmt = fmts[0];
    for (auto f : fmts)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) fmt = f;
    VkExtent2D ext{};
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    std::vector<VkImage> imgs;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> done;  // per swapchain image: safe reuse with MAILBOX
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    // (Re)create the swapchain: the compositor resizes the surface when fullscreen takes effect (OUT_OF_DATE).
    auto make_swapchain = [&]() {
        vkDeviceWaitIdle(dev);
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(win, &pw, &ph);
        ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : VkExtent2D{uint32_t(pw), uint32_t(ph)};
        VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        sci.surface = surf;
        sci.minImageCount = std::max(caps.minImageCount, 5u);  // MAILBOX needs spares: with direct scan-out KWin holds 2
        if (caps.maxImageCount && sci.minImageCount > caps.maxImageCount) sci.minImageCount = caps.maxImageCount;
        sci.imageFormat = fmt.format;
        sci.imageColorSpace = fmt.colorSpace;
        sci.imageExtent = ext;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        sci.presentMode = pm;
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = sc;
        VkSwapchainKHR nsc;
        VK(vkCreateSwapchainKHR(dev, &sci, nullptr, &nsc));
        for (auto v : views) vkDestroyImageView(dev, v, nullptr);
        for (auto d : done) vkDestroySemaphore(dev, d, nullptr);
        if (sc) vkDestroySwapchainKHR(dev, sc, nullptr);
        sc = nsc;
        uint32_t nimg = 0;
        vkGetSwapchainImagesKHR(dev, sc, &nimg, nullptr);
        imgs.resize(nimg);
        vkGetSwapchainImagesKHR(dev, sc, &nimg, imgs.data());
        views.assign(nimg, VK_NULL_HANDLE);
        done.assign(nimg, VK_NULL_HANDLE);
        for (uint32_t i = 0; i < nimg; i++) {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = imgs[i];
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = fmt.format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VK(vkCreateImageView(dev, &vci, nullptr, &views[i]));
            VK(vkCreateSemaphore(dev, &semi, nullptr, &done[i]));
        }
    };
    make_swapchain();
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = qf;
    VkCommandPool pool;
    VK(vkCreateCommandPool(dev, &pci, nullptr, &pool));
    const int kFrames = 2;
    VkCommandBuffer cmds[kFrames];
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = kFrames;
    VK(vkAllocateCommandBuffers(dev, &cai, cmds));
    VkSemaphore acq[kFrames];
    VkFence fence[kFrames];
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (int i = 0; i < kFrames; i++) {
        VK(vkCreateSemaphore(dev, &semi, nullptr, &acq[i]));
        VK(vkCreateFence(dev, &fci, nullptr, &fence[i]));
    }

    Input in;
    in.start();
    FILE* csv = csv_path.empty() ? nullptr : std::fopen(csv_path.c_str(), "w");
    if (csv) std::fprintf(csv, "device,value,event_ns,present_ns,event_to_present_ms\n");
    std::fprintf(stderr, "swag-marker: %ux%u on %s, %s, region %.2f; hold A on any gamepad\n", ext.width, ext.height,
                 SDL_GetDisplayName(chosen), pm == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX" : "FIFO", region);

    const int64_t t0 = mono_ns();
    uint64_t frame = 0;
    bool quit = false;
    std::vector<double> lat_ms;
    int64_t fps_t = t0;
    uint64_t fps_n = 0;
    while (!quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e))
            if (e.type == SDL_EVENT_QUIT || (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE)) quit = true;
        if (seconds > 0 && mono_ns() - t0 > int64_t(seconds * 1e9)) break;
        if (max_fps > 0) {  // pace the render loop; input is still sampled right before recording
            static int64_t next_t = mono_ns();
            int64_t now = mono_ns();
            if (next_t > now) {
                timespec ts{0, long(next_t - now)};
                nanosleep(&ts, nullptr);
            }
            next_t = std::max(next_t + int64_t(1e9 / max_fps), mono_ns() - int64_t(1e9 / max_fps));
        }
        int fi = int(frame % kFrames);
        vkWaitForFences(dev, 1, &fence[fi], VK_TRUE, UINT64_MAX);
        uint32_t ii = 0;
        VkResult ar = vkAcquireNextImageKHR(dev, sc, UINT64_MAX, acq[fi], VK_NULL_HANDLE, &ii);
        if (ar == VK_ERROR_OUT_OF_DATE_KHR) {  // acq[fi] was not signalled: safe to reuse after recreation
            make_swapchain();
            continue;
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
            std::fprintf(stderr, "swag-marker: acquire %d\n", ar);
            break;
        }
        vkResetFences(dev, 1, &fence[fi]);
        // State sampled as late as possible: right before recording.
        std::vector<Change> shown;
        {
            std::lock_guard<std::mutex> l(in.mu);
            shown.assign(in.pending.begin(), in.pending.end());
            in.pending.clear();
        }
        const bool on = in.held > 0;
        VkCommandBuffer cb = cmds[fi];
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        b.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.image = imgs[ii];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cb, &di);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = views[ii];
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0, 0, 0, 1}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, ext};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cb, &ri);
        std::vector<VkClearRect> rects;
        // moving bar: always some motion, so every vblank is a new frame for the capture
        uint32_t bw = std::max(8u, ext.width / 120);
        uint32_t bx = uint32_t((uint64_t(mono_ns() - t0) / 1000000 * (ext.width - bw) / 2000) % (ext.width - bw));  // 2 s per sweep
        VkClearAttachment grey{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        grey.clearValue.color = {{0.25f, 0.25f, 0.25f, 1}};
        VkClearRect bar{{{int32_t(bx), int32_t(ext.height - ext.height / 20)}, {bw, ext.height / 20}}, 0, 1};
        vkCmdClearAttachments(cb, 1, &grey, 1, &bar);
        if (on) {
            VkClearAttachment white{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
            white.clearValue.color = {{1, 1, 1, 1}};
            uint32_t w = uint32_t(ext.width * region), h = uint32_t(ext.height * region);
            VkClearRect r{{{int32_t((ext.width - w) / 2), int32_t((ext.height - h) / 2)}, {w, h}}, 0, 1};
            vkCmdClearAttachments(cb, 1, &white, 1, &r);
        }
        vkCmdEndRendering(cb);
        b.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        b.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier2(cb, &di);
        vkEndCommandBuffer(cb);
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &acq[fi];
        si.pWaitDstStageMask = &ws;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &done[ii];
        VK(vkQueueSubmit(q, 1, &si, fence[fi]));
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &done[ii];
        pi.swapchainCount = 1;
        pi.pSwapchains = &sc;
        pi.pImageIndices = &ii;
        int64_t tp = mono_ns();
        VkResult pr = vkQueuePresentKHR(q, &pi);
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) {
            make_swapchain();
        } else if (pr != VK_SUCCESS) {
            std::fprintf(stderr, "swag-marker: present %d\n", pr);
            break;
        }
        for (auto& c : shown) {
            double ms = double(tp - c.ev_ns) / 1e6;
            if (c.value) lat_ms.push_back(ms);
            if (csv) std::fprintf(csv, "\"%s\",%d,%lld,%lld,%.3f\n", c.dev.c_str(), c.value, (long long)c.ev_ns, (long long)tp, ms);
        }
        frame++;
        fps_n++;
        if (tp - fps_t > 5'000'000'000ll) {
            std::fprintf(stderr, "swag-marker: %.0f fps, %zu presses so far\n", double(fps_n) * 1e9 / double(tp - fps_t),
                         lat_ms.size());
            fps_t = tp;
            fps_n = 0;
        }
    }
    vkDeviceWaitIdle(dev);
    in.stop();
    if (csv) std::fclose(csv);
    if (!lat_ms.empty()) {
        std::sort(lat_ms.begin(), lat_ms.end());
        std::printf("presses %zu: event -> present p50 %.2f p99 %.2f max %.2f ms\n", lat_ms.size(),
                    lat_ms[lat_ms.size() / 2], lat_ms[size_t(lat_ms.size() * 0.99)], lat_ms.back());
    } else {
        std::printf("presses 0\n");
    }
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
