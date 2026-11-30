/* ccomp: an X11 compositor drawn with Vulkan. Rounded corners, soft shadows, and windows not in
 * use dimmed a little.
 *
 *   ccomp       run it (exits if another compositor is running)
 *   pkill -USR1 ccomp   re-read the glow colour from cbar's colour file
 *   ccomp -e [1|0]      e-ink on or off, or switched over without a number; works beside a running ccomp
 *   pkill -USR2 ccomp   e-ink: a full refresh, which clears the ghosts
 *   ccomp -l    list the windows as ccomp sees them, top first, and whether the top one would be shown
 *               directly; changes nothing, so it can run beside another compositor
 *
 * Every top-level window is redirected off screen (Composite). For each one, ccomp makes a Vulkan
 * image in plain row-by-row memory and hands it to the X server as a pixmap (DRI3); when the window
 * changes (Damage) the X server copies it there on the GPU. The X server does not say how its own
 * pixmaps are laid out, so reading those directly goes wrong near their edges; in memory ccomp laid
 * out itself, every pixel is where it expects. Then the screen is drawn again in one pass: the
 * wallpaper, then each window bottom to top with a shader that rounds it, dims it and puts its
 * shadow under it. Frames go out on vsync to the overlay window.
 *
 * Only what changed is copied and drawn: the changed part of a window is copied, and a frame
 * redraws only the part of the screen that changed since the frame buffer it reuses was last drawn.
 *
 * Stained glass: see-through windows of the classes in the config (Alacritty) show what is behind
 * them blurred (dual Kawase, in passes at half, a quarter and an eighth of the size) with its colours
 * deepened, under their own contents.
 *
 * Terminals (gradient_classes) can get a gradient on their bold text and a CRT-like bloom
 * round their bright text.
 *
 * Ordinary windows animate: they grow in when opened, shrink away when closed (ccomp keeps its copy
 * of a closed window until then), fade on workspace switches and slide when moved. While a
 * fullscreen window is on top, compositing stops altogether and the screen shows it directly.
 *
 * E-ink, while the root window's _CCOMP_EINK is 1 (cbar's dashboard switches it): each finished
 * frame is copied out of the swapchain, redrawn as electronic paper by a compute shader that keeps
 * what the panel showed before (pixels that take a moment to change, faint ghosts), and copied back.
 *
 * If it exits or crashes, the X server shows the windows directly again by itself.
 *
 * Settings are compiled in: edit config.h (made from config.def.h on the first build) and run make.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/dri3.h>
#include <xcb/shape.h>
#include <xcb/sync.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#define VK_USE_PLATFORM_XCB_KHR
#include <vulkan/vulkan.h>

#include "config.h"

static const uint32_t vert_spv[] =
#include "shaders/win.vert.inc"
    ;
static const uint32_t frag_spv[] =
#include "shaders/win.frag.inc"
    ;
static const uint32_t blur_spv[] =
#include "shaders/blur.frag.inc"
    ;
static const uint32_t glass_spv[] =
#include "shaders/glass.frag.inc"
    ;
static const uint32_t bloom_spv[] =
#include "shaders/bloom.frag.inc"
    ;
static const uint32_t eink_spv[] =
#include "shaders/eink.comp.inc"
    ;

static void die(const char *msg) {
    fprintf(stderr, "ccomp: %s\n", msg);
    exit(1);
}

#define VK(call)                                                                                                       \
    do {                                                                                                               \
        VkResult r_ = (call);                                                                                          \
        if (r_ != VK_SUCCESS) {                                                                                        \
            fprintf(stderr, "ccomp: %s failed: %d\n", #call, r_);                                                      \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

/* ---------------------------------------------------------------------------- X --- */
static xcb_connection_t *c;
static xcb_window_t root, overlay;
static int sw, sh; /* screen size */
static uint8_t damage_event;
static xcb_sync_fence_t copy_fence; /* 0 without the SYNC extension */

enum { A_ACTIVE, A_TYPE, A_WM_STATE, A_ROOTPMAP, A_ESETROOT, T_DOCK, T_DESKTOP, T_MENU, T_POPUP, T_DROPDOWN, T_TOOLTIP,
       T_NOTIFICATION, T_DND, T_COMBO, A_EINK, A_COUNT };
static const char *atom_names[A_COUNT] = {
    "_NET_ACTIVE_WINDOW", "_NET_WM_WINDOW_TYPE", "WM_STATE", "_XROOTPMAP_ID", "ESETROOT_PMAP_ID",
    "_NET_WM_WINDOW_TYPE_DOCK", "_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_WINDOW_TYPE_MENU",
    "_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", "_NET_WM_WINDOW_TYPE_TOOLTIP",
    "_NET_WM_WINDOW_TYPE_NOTIFICATION", "_NET_WM_WINDOW_TYPE_DND", "_NET_WM_WINDOW_TYPE_COMBO", "_CCOMP_EINK"};
static xcb_atom_t atoms[A_COUNT];

static xcb_atom_t intern(const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_NONE;
    free(r);
    return a;
}

/* First 32-bit value of a property, or 0. */
static uint32_t prop32(xcb_window_t w, xcb_atom_t prop) {
    xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 0, w, prop, XCB_ATOM_ANY, 0, 1), NULL);
    uint32_t v = r && xcb_get_property_value_length(r) >= 4 ? *(uint32_t *)xcb_get_property_value(r) : 0;
    free(r);
    return v;
}

/* A path from the config, with a leading ~ meaning $HOME. */
static const char *config_path(const char *p, char *out, size_t n) {
    const char *home = getenv("HOME");
    snprintf(out, n, "%s%s", p[0] == '~' && home ? home : "", p + (p[0] == '~' && home));
    return out;
}

/* One colour from a polybar-style colour file ("name = [aa]rrggbb"), or fallback. */
static uint32_t file_color(const char *name, uint32_t fallback) {
    uint32_t rgb = fallback;
    char path[1024], line[128], key[32], hex[32];
    config_path(colorfile, path, sizeof path);
    FILE *f = *name ? fopen(path, "r") : NULL;
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, " %31[a-z-] = %31[#0-9a-fA-F]", key, hex) == 2 && !strcmp(key, name)) {
            const char *h = hex[0] == '#' ? hex + 1 : hex;
            rgb = (uint32_t)strtoul(h, NULL, 16) & 0xffffff;
        }
    if (f) fclose(f);
    return rgb;
}

/* The focused window's border: from, to (rgb), on, and the angle in radians in to's w. */
static float border_grad[8];

/* The glow's colour, from the colour file so it matches the bar; lifted so it shows as light on a
 * dark desktop. Without the file, shadow_color. And the border gradient's colours. */
static float glow[3];

static void load_colors(void) {
    uint32_t rgb = file_color(glow_key, shadow_color);
    uint32_t base = file_color(border_color, border_fallback);
    for (int i = 0; i < 3; i++) { /* lighter at the start, darker at the end, as cbar shades its letters */
        float ch = (float)(base >> (16 - 8 * i) & 255) / 255.0f;
        border_grad[i] = ch + (1 - ch) * border_light / 100.0f;
        border_grad[4 + i] = ch * (1 - border_dark / 100.0f);
    }
    border_grad[7] = border_angle * 3.14159265f / 180.0f;
    float ch[3] = {(rgb >> 16 & 255) / 255.0f, (rgb >> 8 & 255) / 255.0f, (rgb & 255) / 255.0f};
    float top = ch[0] > ch[1] ? (ch[0] > ch[2] ? ch[0] : ch[2]) : (ch[1] > ch[2] ? ch[1] : ch[2]);
    float k = glow_brightness > 0 && top > 0 ? glow_brightness / top : 1; /* same hue, lit up */
    for (int i = 0; i < 3; i++) glow[i] = ch[i] * k > 1 ? 1 : ch[i] * k;
}

/* ---------------------------------------------------------------------- Vulkan --- */
static VkInstance inst;
static VkPhysicalDevice gpu;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfamily;
static VkSurfaceKHR surface;
static VkSwapchainKHR swapchain;
static VkFormat sc_format;
static uint32_t sc_count;
static VkImage sc_images[8];
static VkImageView sc_views[8];
static VkSemaphore sc_done[8]; /* rendering finished, per swapchain image */
static long sc_drawn[8]; /* frame number each buffer was last drawn as; 0 = never */
static PFN_vkWaitForPresentKHR wait_present; /* VK_KHR_present_wait; NULL without it */
static uint64_t presented; /* the last frame handed to the screen (its present id); 0 = none on this swapchain */
static VkDescriptorSetLayout set_layout;
static VkPipelineLayout pipe_layout;
static VkPipeline pipeline, glass_pipe, blur_pipe, bloom_pipe;
/* An image on the GPU and the descriptor set that samples it. */
struct gpuimg {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkDescriptorSet set;
    int w, h;
    int dmabuf; /* the memory as a dma-buf, to ask when the X server's copies into it are done; 0: none */
    int fresh;  /* the X server was asked to copy into it since the last frame */
};
enum { MAX_LEVELS = 5 };
static struct gpuimg level[MAX_LEVELS]; /* the blur's working images: level k is the screen at 1/2^k size */
static int can_blur; /* the swapchain can be read back, so stained glass works */
static int queue_computes; /* the queue runs compute shaders too (e-ink) */
static int can_eink; /* and the swapchain can be written by copies, in 8-bit RGBA or BGRA, so e-ink works */
static VkDescriptorSetLayout eink_set_layout;
static VkPipelineLayout eink_layout;
static VkPipeline eink_pipe;
static VkDescriptorPool pool;
static VkSampler sampler;
static VkCommandPool cmd_pool;
enum { FRAMES = 2 };
static struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired;
    VkSemaphore copied; /* the X server's copies into what the frame reads are done */
} frames[FRAMES];
static int frame_no;
static PFN_vkGetMemoryFdKHR get_memory_fd;
static PFN_vkImportSemaphoreFdKHR import_semaphore_fd; /* NULL without VK_KHR_external_semaphore_fd */

struct push {
    float rect[4], screen[2], radius, dim, shadow, sigma, shadow_off[2], opacity, margin, border, pad_, shadow_color[4];
    float uv[4]; /* the part of the image drawn in rect */
    float marker[4], grad[4]; /* bold text's gradient: its colour and on; line height, first line, top, bottom */
    uint32_t bold_colors[8];  /* and the terminal's bright colours, which coloured bold text is drawn in (0xRRGGBB) */
    float bloom[4];           /* text's glow: strength, radius, threshold; w: 1 = the image drawn is the glow */
    float border_grad[8];     /* the border's gradient: from (w: on), to (w: angle) */
};
struct eink_push { /* eink.comp's */
    float paper[4], ink[4]; /* colours; the paper's grain, how much colour shows */
    float tone[4];          /* contrast, gamma, grey levels, ghost strength */
    float step[4];          /* how far pixels and ghosts move this frame, refresh flash, invert */
    int32_t size[2], swap, fresh;
};

static void pick_gpu(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, NULL);
    if (!n) die("no Vulkan device");
    VkPhysicalDevice list[8];
    if (n > 8) n = 8;
    vkEnumeratePhysicalDevices(inst, &n, list);
    gpu = list[0];
    for (uint32_t i = 0; i < n; i++) { /* Mesa's RADV if there are two drivers for one card */
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(list[i], &p);
        if (strstr(p.deviceName, "RADV")) gpu = list[i];
    }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &nq, qp);
    for (qfamily = 0; qfamily < nq; qfamily++) {
        VkBool32 present = 0;
        vkGetPhysicalDeviceSurfaceSupportKHR(gpu, qfamily, surface, &present);
        if ((qp[qfamily].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) break;
    }
    if (qfamily == nq) die("no queue that can draw and present");
    queue_computes = (qp[qfamily].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
}

static VkShaderModule shader(const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m;
    VK(vkCreateShaderModule(dev, &ci, NULL, &m));
    return m;
}

static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps));
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[32];
    if (nf > 32) nf = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &nf, fmts);
    sc_format = fmts[0].format;
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) sc_format = fmts[i].format;
    can_blur = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    can_eink = can_blur && queue_computes && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
               (sc_format == VK_FORMAT_B8G8R8A8_UNORM || sc_format == VK_FORMAT_R8G8B8A8_UNORM);
    presented = 0; /* present ids belong to a swapchain */
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = count,
        .imageFormat = sc_format, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = {(uint32_t)sw, (uint32_t)sh}, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (can_blur ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0) |
                      (can_eink ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0),
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR, /* vsync */
        .clipped = VK_TRUE, .oldSwapchain = swapchain};
    VkSwapchainKHR old = swapchain;
    VK(vkCreateSwapchainKHR(dev, &ci, NULL, &swapchain));
    for (uint32_t i = 0; i < sc_count; i++) {
        vkDestroyImageView(dev, sc_views[i], NULL);
        vkDestroySemaphore(dev, sc_done[i], NULL);
    }
    if (old) vkDestroySwapchainKHR(dev, old, NULL);
    memset(sc_drawn, 0, sizeof sc_drawn);
    sc_count = 8;
    VK(vkGetSwapchainImagesKHR(dev, swapchain, &sc_count, sc_images));
    for (uint32_t i = 0; i < sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sc_format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK(vkCreateImageView(dev, &vi, NULL, &sc_views[i]));
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(dev, &si, NULL, &sc_done[i]));
    }
}

/* A pipeline drawing win.vert's quad with the given fragment shader, into images of `format`;
 * `blend`: premultiplied "over", else replace. */
static VkPipeline make_pipeline(VkShaderModule vs, const uint32_t *fs_code, size_t fs_size, VkFormat format, int blend_on) {
    VkShaderModule fs = shader(fs_code, fs_size);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                            .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                 .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = blend_on ? VK_TRUE : VK_FALSE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &blend};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                           .colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo,
                                       .stageCount = 2, .pStages = stages, .pVertexInputState = &vin,
                                       .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds,
                                       .layout = pipe_layout};
    VkPipeline pipe;
    VK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));
    vkDestroyShaderModule(dev, fs, NULL);
    return pipe;
}

static void gpuimg_free(struct gpuimg *g);

/* A w x h image in video memory, with a view of it but no descriptor set. 0 if there is no room. */
static int make_image(struct gpuimg *g, int w, int h, VkFormat format, VkImageUsageFlags usage) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
    memset(g, 0, sizeof *g);
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                             .format = format, .extent = {(uint32_t)w, (uint32_t)h, 1},
                             .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    /* a call that fails leaves its handle undefined, so each is stored only once made, and the
     * cleanup frees exactly those */
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    if (vkCreateImage(dev, &ici, NULL, &image) != VK_SUCCESS) return 0;
    g->image = image;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, g->image, &req);
    uint32_t type = 0;
    while (type < mp.memoryTypeCount && !((req.memoryTypeBits & (1u << type)) &&
                                           (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
        type++;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                               .memoryTypeIndex = type};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g->image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    int ok = type < mp.memoryTypeCount && vkAllocateMemory(dev, &ai, NULL, &mem) == VK_SUCCESS;
    if (ok) g->mem = mem;
    ok = ok && vkBindImageMemory(dev, g->image, g->mem, 0) == VK_SUCCESS;
    ok = ok && vkCreateImageView(dev, &vi, NULL, &view) == VK_SUCCESS;
    if (ok) g->view = view;
    if (!ok) {
        gpuimg_free(g);
        return 0;
    }
    g->w = w, g->h = h;
    return 1;
}

/* A w x h image only ccomp draws into and reads, kept in the GENERAL layout. 0 if there is no room
 * for it (video memory full while a game runs, or the descriptor pool): what needs it is skipped,
 * rather than ccomp quitting. */
static int make_target(struct gpuimg *g, int w, int h) {
    if (!make_image(g, w, h, VK_FORMAT_B8G8R8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return 0;
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    if (vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) {
        gpuimg_free(g);
        return 0;
    }
    g->set = set;
    VkDescriptorImageInfo dii = {.imageView = g->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->set,
                                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                .pImageInfo = &dii};
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);
    return 1;
}

/* The blur's working images, for the current screen size. If one can't be made, stained glass is
 * off (blur_behind checks) until the screen next changes size. */
static void make_levels(void) {
    for (int k = 1; k < MAX_LEVELS; k++) {
        if (level[k].image) gpuimg_free(&level[k]);
        if (!make_target(&level[k], (sw >> k) > 0 ? sw >> k : 1, (sh >> k) > 0 ? sh >> k : 1))
            fprintf(stderr, "ccomp: no room for the glass blur's images; stained glass is off\n");
    }
}

static void vulkan_init(void) {
    const char *iexts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "ccomp",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = iexts};
    /* the loader maps in every installed driver; load only RADV (pick_gpu wants it anyway), which keeps
     * AMDVLK's ~26 MB out of memory. If RADV is not there, load them all after all. */
    int only_radv = !getenv("VK_LOADER_DRIVERS_SELECT") && !setenv("VK_LOADER_DRIVERS_SELECT", "*radeon*", 0);
    VK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t ngpu = 0;
    if (only_radv && (vkEnumeratePhysicalDevices(inst, &ngpu, NULL) != VK_SUCCESS || !ngpu)) {
        vkDestroyInstance(inst, NULL);
        unsetenv("VK_LOADER_DRIVERS_SELECT");
        VK(vkCreateInstance(&ici, NULL, &inst));
    }
    /* Vulkan presents through a connection of its own. Mesa's WSI reads its Present events from the
     * connection on a thread of its own, and on ours that thread also pulled in our events while the
     * main loop slept in poll() on the socket: a window's damage then waited for the next thing to
     * arrive, a frame or two later. */
    xcb_connection_t *wsi = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(wsi)) die("can't open a second connection to the X server for Vulkan");
    VkXcbSurfaceCreateInfoKHR sci = {.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, .connection = wsi,
                                     .window = overlay};
    VK(vkCreateXcbSurfaceKHR(inst, &sci, NULL, &surface));
    pick_gpu();

    const char *dexts[8] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                            VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
                            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    uint32_t ndexts = 5;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfamily,
                                   .queueCount = 1, .pQueuePriorities = &prio};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE};
    /* present_wait: wait for the last frame to be on screen before drawing the next. Without it, while
     * something redraws all the time, finished frames queue up for the screen (FIFO, four buffers)
     * and what it shows lags ~3 frames behind. */
    VkPhysicalDevicePresentWaitFeaturesKHR fwait = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    VkPhysicalDevicePresentIdFeaturesKHR fid = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .pNext = &fwait};
    uint32_t next = 0;
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &next, NULL);
    VkExtensionProperties *ext = malloc(next * sizeof *ext);
    if (ext && vkEnumerateDeviceExtensionProperties(gpu, NULL, &next, ext) == VK_SUCCESS) {
        int has = 0;
        for (uint32_t i = 0; i < next; i++) {
            if (!strcmp(ext[i].extensionName, VK_KHR_PRESENT_ID_EXTENSION_NAME)) has |= 1;
            if (!strcmp(ext[i].extensionName, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) has |= 2;
            if (!strcmp(ext[i].extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) has |= 4;
        }
        if (has & 4) dexts[ndexts++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fid};
        if ((has & 3) == 3) vkGetPhysicalDeviceFeatures2(gpu, &f2);
        if ((has & 3) == 3 && fid.presentId && fwait.presentWait) {
            dexts[ndexts++] = VK_KHR_PRESENT_ID_EXTENSION_NAME, dexts[ndexts++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
            fid.pNext = &fwait, fwait.pNext = NULL, f13.pNext = &fid;
        }
    }
    free(ext);
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = ndexts, .ppEnabledExtensionNames = dexts};
    VK(vkCreateDevice(gpu, &dci, NULL, &dev));
    if (f13.pNext) wait_present = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(dev, "vkWaitForPresentKHR");
    import_semaphore_fd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(dev, "vkImportSemaphoreFdKHR");
    vkGetDeviceQueue(dev, qfamily, 0, &queue);
    get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
    if (!get_memory_fd) die("no vkGetMemoryFdKHR");

    create_swapchain();

    VkSamplerCreateInfo smp = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                               .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VK(vkCreateSampler(dev, &smp, NULL, &sampler));
    VkDescriptorSetLayoutBinding b = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                                      .pImmutableSamplers = &sampler};
    VkDescriptorSetLayoutCreateInfo dl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = 1, .pBindings = &b};
    VK(vkCreateDescriptorSetLayout(dev, &dl, NULL, &set_layout));
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
    VkDescriptorPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                      .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = 1024,
                                      .poolSizeCount = 2, .pPoolSizes = ps};
    VK(vkCreateDescriptorPool(dev, &pci, NULL, &pool));
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct push)};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK(vkCreatePipelineLayout(dev, &pl, NULL, &pipe_layout));

    VkShaderModule vs = shader(vert_spv, sizeof vert_spv);
    pipeline = make_pipeline(vs, frag_spv, sizeof frag_spv, sc_format, 1);
    glass_pipe = make_pipeline(vs, glass_spv, sizeof glass_spv, sc_format, 1);
    blur_pipe = make_pipeline(vs, blur_spv, sizeof blur_spv, VK_FORMAT_B8G8R8A8_UNORM, 0);
    bloom_pipe = make_pipeline(vs, bloom_spv, sizeof bloom_spv, VK_FORMAT_B8G8R8A8_UNORM, 0);
    vkDestroyShaderModule(dev, vs, NULL);

    /* e-ink: a compute shader reading the frame, keeping the panel's state and writing the result */
    VkDescriptorSetLayoutBinding eb[3] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .pImmutableSamplers = &sampler},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo edl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .bindingCount = 3, .pBindings = eb};
    VK(vkCreateDescriptorSetLayout(dev, &edl, NULL, &eink_set_layout));
    VkPushConstantRange epr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct eink_push)};
    VkPipelineLayoutCreateInfo epl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                      .pSetLayouts = &eink_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &epr};
    VK(vkCreatePipelineLayout(dev, &epl, NULL, &eink_layout));
    VkShaderModule cs = shader(eink_spv, sizeof eink_spv);
    VkComputePipelineCreateInfo ecp = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = eink_layout,
                                       .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                 .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main"}};
    VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ecp, NULL, &eink_pipe));
    vkDestroyShaderModule(dev, cs, NULL);

    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfamily};
    VK(vkCreateCommandPool(dev, &cpi, NULL, &cmd_pool));
    for (int i = 0; i < FRAMES; i++) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmd_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK(vkAllocateCommandBuffers(dev, &ai, &frames[i].cmd));
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        VK(vkCreateFence(dev, &fi, NULL, &frames[i].fence));
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(dev, &si, NULL, &frames[i].acquired));
        VK(vkCreateSemaphore(dev, &si, NULL, &frames[i].copied));
    }
    make_levels();
}

/* ------------------------------------------------------------ pixmaps on the GPU --- */
/* Images given up while the GPU may still be drawing from them, freed once it cannot be. */
static struct {
    struct {
        struct gpuimg g;
        long frame; /* the last frame that may use it */
    } *e;
    int n, cap;
} trash;
static long frames_drawn; /* frames handed to the GPU so far */

static void trash_image(struct gpuimg *g) {
    if (trash.n == trash.cap && !(trash.e = realloc(trash.e, (size_t)(trash.cap = trash.cap ? trash.cap * 2 : 16) * sizeof *trash.e)))
        die("out of memory");
    trash.e[trash.n].g = *g;
    trash.e[trash.n].frame = frames_drawn;
    trash.n++;
    memset(g, 0, sizeof *g);
}

/* Free what no frame up to `done` can still be using. */
static void empty_trash(long done) {
    for (int i = trash.n - 1; i >= 0; i--)
        if (trash.e[i].frame <= done) {
            gpuimg_free(&trash.e[i].g);
            trash.e[i] = trash.e[--trash.n];
        }
}

static void gpuimg_free(struct gpuimg *g) {
    if (g->set) vkFreeDescriptorSets(dev, pool, 1, &g->set);
    if (g->view) vkDestroyImageView(dev, g->view, NULL);
    if (g->image) vkDestroyImage(dev, g->image, NULL);
    if (g->mem) vkFreeMemory(dev, g->mem, NULL);
    if (g->dmabuf > 0) close(g->dmabuf);
    memset(g, 0, sizeof *g);
}

/* A w x h image ccomp owns, in plain row-by-row memory, and the X pixmap of the given depth that
 * draws into the same memory: what the X server draws there, Vulkan reads without a copy. */
static int make_shared(int w, int h, int depth, struct gpuimg *g, xcb_pixmap_t *pixmap) {
    *pixmap = 0;
    VkExternalMemoryImageCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext, .imageType = VK_IMAGE_TYPE_2D,
                             .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {(uint32_t)w, (uint32_t)h, 1}, .mipLevels = 1,
                             .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    if (vkCreateImage(dev, &ici, NULL, &g->image) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, g->image, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++) /* in video memory, if it can be */
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if (req.memoryTypeBits & (1u << i)) type = i;
    /* Mesa's own flag for memory shared with the X server (what its WSI sets on swapchain images):
     * without it RADV makes the buffer explicitly synced, so the kernel files the X server's
     * copies into it as bookkeeping only, and await_copies() finds no fence to wait for. Other
     * drivers ignore it. */
    struct { VkStructureType sType; const void *pNext; bool implicit_sync; } wsi = {
        .sType = (VkStructureType)1000001003 /* VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA */, .implicit_sync = true};
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &wsi,
                                         .image = g->image};
    VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &exp,
                               .allocationSize = req.size, .memoryTypeIndex = type};
    if (type == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &g->mem) != VK_SUCCESS ||
        vkBindImageMemory(dev, g->image, g->mem, 0) != VK_SUCCESS) {
        gpuimg_free(g);
        return 0;
    }
    VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout lay;
    vkGetImageSubresourceLayout(dev, g->image, &sub, &lay);
    VkMemoryGetFdInfoKHR gfi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = g->mem,
                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    if (get_memory_fd(dev, &gfi, &fd) != VK_SUCCESS || lay.offset != 0) {
        if (fd >= 0) close(fd);
        gpuimg_free(g);
        return 0;
    }
    if (import_semaphore_fd && fd > 0) g->dmabuf = dup(fd); /* ours to keep; the X server takes fd */
    if (g->dmabuf < 0) g->dmabuf = 0;
    *pixmap = xcb_generate_id(c); /* the X server takes the fd */
    xcb_generic_error_t *e = xcb_request_check(c, xcb_dri3_pixmap_from_buffer_checked(c, *pixmap, root, (uint32_t)req.size,
        (uint16_t)w, (uint16_t)h, (uint16_t)lay.rowPitch, (uint8_t)depth, 32, fd));
    if (e) {
        free(e);
        *pixmap = 0;
        gpuimg_free(g);
        return 0;
    }

    /* a window without alpha has garbage there: read it as opaque */
    VkComponentMapping map = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                              depth == 32 ? VK_COMPONENT_SWIZZLE_IDENTITY : VK_COMPONENT_SWIZZLE_ONE};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g->image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM, .components = map,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    if (vkCreateImageView(dev, &vi, NULL, &g->view) != VK_SUCCESS || vkAllocateDescriptorSets(dev, &dai, &g->set) != VK_SUCCESS) {
        xcb_free_pixmap(c, *pixmap);
        *pixmap = 0;
        gpuimg_free(g);
        return 0;
    }
    VkDescriptorImageInfo dii = {.imageView = g->view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->set, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii};
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);
    g->w = w, g->h = h;
    return 1;
}

/* ---------------------------------------------------------------------- windows --- */
enum { K_NORMAL, K_POPUP, K_FLAT, K_NOSHADOW };
enum { MAX_PIECES = 16, MAX_HOLES = 8 };
enum { AN_NONE, AN_OPEN, AN_CLOSE, AN_SHOW, AN_HIDE, AN_MOVE };
struct win {
    xcb_window_t id, client;
    int x, y, w, h, bw, depth;
    int mapped, override, kind;
    int ghost;           /* InputOnly: never drawn, kept only so restacking above it lands in the right place */
    int glass;           /* stained glass behind it */
    int bold_gradient;   /* a terminal whose bold text gets the gradient */
    xcb_damage_damage_t damage;
    xcb_xfixes_region_t dregion; /* what changed since the last copy, taken out of damage each frame */
    xcb_pixmap_t src;    /* the window's contents, as the X server keeps them */
    xcb_pixmap_t copy;   /* our copy of them, which the GPU reads */
    xcb_gcontext_t gc;
    struct gpuimg img;
    struct gpuimg glow[2]; /* a terminal's glow at half size, and the blur's other half; made in make_glow */
    int glow_dirty;      /* what it shows changed since its glow was made */
    int nholes;          /* the windows inside a terminal (ueberzugpp's pictures), left out of its glow */
    int hole[MAX_HOLES][4]; /* x0, y0, x1, y1 of each, in the window with its border */
    struct gpuimg blur;  /* glass: the blur of what is under it, kept while that stays the same (level 1's size) */
    int blur_stale[4];   /* where on the screen what is under it changed since: x0, y0, x1, y1; none if x1 <= x0 */
    int stale;           /* needs its pixmaps made and imported again */
    int changed;         /* drawn into since the last copy */
    int ever_mapped;     /* shown before: mapping it again is a workspace switch, not an opening */
    int dead;            /* destroyed, kept only to finish closing */
    int anim;            /* AN_* */
    double anim_start;
    float from_opacity;  /* closing or hiding: where the fade starts */
    float from[4];       /* moving: the rectangle it slides from */
    int npieces;         /* shaped (SHAPE extension): its separate parts, drawn each on its own; 0 = all of it */
    int piece[MAX_PIECES][4]; /* x, y, w, h of each part, in the window with its border */
};
static struct win *wins;
static int nwins, cwins;
static xcb_window_t active; /* the client window with focus */
static struct gpuimg wallpaper;
static xcb_pixmap_t wallpaper_pixmap, wallpaper_copy; /* the root's, and ours */
static int dirty = 1;
static int unredirected; /* a fullscreen window is shown directly */

/* Parts of the screen, as a few boxes (x0, y0, x1, y1). One box round all of them would mostly be
 * the whole screen: what changes is often small and far apart, like the wallpaper's packets. */
enum { MAX_BOXES = 8 };
struct region {
    int n;
    int b[MAX_BOXES][4];
};
static long box_area(const int *b) { return (long)(b[2] - b[0]) * (b[3] - b[1]); }

/* Add a box. It joins one it overlaps or nearly touches when that wastes little, and when there
 * are too many, the one it wastes least joining. */
static void region_add(struct region *g, int x0, int y0, int x1, int y1) {
    if (x1 <= x0 || y1 <= y0) return;
    int a[4] = {x0, y0, x1, y1};
    for (;;) {
        int best = -1;
        long least = 0;
        for (int i = 0; i < g->n; i++) {
            const int *b = g->b[i];
            int u[4] = {a[0] < b[0] ? a[0] : b[0], a[1] < b[1] ? a[1] : b[1], a[2] > b[2] ? a[2] : b[2], a[3] > b[3] ? a[3] : b[3]};
            int o[4] = {a[0] > b[0] ? a[0] : b[0], a[1] > b[1] ? a[1] : b[1], a[2] < b[2] ? a[2] : b[2], a[3] < b[3] ? a[3] : b[3]};
            long overlap = o[2] > o[0] && o[3] > o[1] ? box_area(o) : 0;
            long waste = box_area(u) - (box_area(a) + box_area(b) - overlap); /* drawn though not changed */
            if (best < 0 || waste < least) best = i, least = waste;
        }
        if (best < 0 || (least > 64 * 64 && g->n < MAX_BOXES)) break;
        const int *b = g->b[best]; /* join them, and see whether the bigger box now joins another */
        if (b[0] < a[0]) a[0] = b[0];
        if (b[1] < a[1]) a[1] = b[1];
        if (b[2] > a[2]) a[2] = b[2];
        if (b[3] > a[3]) a[3] = b[3];
        memcpy(g->b[best], g->b[--g->n], sizeof g->b[0]);
    }
    memcpy(g->b[g->n++], a, sizeof a);
}

/* Only what is on the screen counts. */
static void region_clip(struct region *g) {
    for (int i = g->n - 1; i >= 0; i--) {
        int *b = g->b[i];
        if (b[0] < 0) b[0] = 0;
        if (b[1] < 0) b[1] = 0;
        if (b[2] > sw) b[2] = sw;
        if (b[3] > sh) b[3] = sh;
        if (b[2] <= b[0] || b[3] <= b[1]) memcpy(b, g->b[--g->n], sizeof g->b[0]);
    }
}

/* What the next frame must redraw: everything, or those parts of the screen. */
static int redraw_all = 1;
static struct region pending;
static void redraw_box(int x0, int y0, int x1, int y1) { region_add(&pending, x0, y0, x1, y1); }
static void changed_all(void) { dirty = 1, redraw_all = 1; }

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static struct win *find(xcb_window_t id) {
    for (int i = 0; i < nwins; i++)
        if (wins[i].id == id && !wins[i].dead) return &wins[i];
    return NULL;
}

/* The window inside a frame that has WM_STATE: the application's own. */
static xcb_window_t client_of(xcb_window_t w, int depth) {
    xcb_get_property_reply_t *p = xcb_get_property_reply(c, xcb_get_property(c, 0, w, atoms[A_WM_STATE], XCB_ATOM_ANY, 0, 0), NULL);
    int has = p && p->type != XCB_NONE;
    free(p);
    if (has) return w;
    if (depth > 2) return XCB_NONE;
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, xcb_query_tree(c, w), NULL);
    xcb_window_t found = XCB_NONE;
    if (t) {
        xcb_window_t *kids = xcb_query_tree_children(t);
        for (int i = xcb_query_tree_children_length(t) - 1; i >= 0 && !found; i--) found = client_of(kids[i], depth + 1);
        free(t);
    }
    return found;
}

static int class_in(xcb_window_t w, const char **classes) {
    xcb_get_property_reply_t *p = xcb_get_property_reply(c, xcb_get_property(c, 0, w, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 64), NULL);
    int flat = 0;
    if (p) {
        const char *s = xcb_get_property_value(p);
        int len = xcb_get_property_value_length(p);
        for (int off = 0; off < len && !flat;) { /* instance\0class\0 */
            for (int k = 0; classes[k] && !flat; k++) flat = !strncmp(s + off, classes[k], (size_t)(len - off));
            off += (int)strnlen(s + off, (size_t)(len - off)) + 1;
        }
        free(p);
    }
    return flat;
}

static void read_palette(void);

/* The shown windows inside a terminal's: pictures, as ueberzugpp draws yazi's previews in a child of
 * the terminal's window. They are part of its pixmap but are not text, so they must not glow. */
static void read_holes(struct win *w) {
    w->nholes = 0;
    xcb_window_t parent = w->client ? w->client : w->id;
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, xcb_query_tree(c, parent), NULL);
    if (!t) return;
    xcb_window_t *kids = xcb_query_tree_children(t);
    for (int i = 0; i < xcb_query_tree_children_length(t) && w->nholes < MAX_HOLES; i++) {
        xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, kids[i]), NULL);
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, kids[i]), NULL);
        xcb_translate_coordinates_reply_t *p = xcb_translate_coordinates_reply(c, xcb_translate_coordinates(c, kids[i], w->id, 0, 0), NULL);
        if (a && g && p && a->map_state == XCB_MAP_STATE_VIEWABLE && a->_class == XCB_WINDOW_CLASS_INPUT_OUTPUT) {
            int *h = w->hole[w->nholes++]; /* translated: from inside its border to inside the frame's */
            h[0] = p->dst_x - g->border_width + w->bw, h[1] = p->dst_y - g->border_width + w->bw;
            h[2] = p->dst_x + g->width + g->border_width + w->bw, h[3] = p->dst_y + g->height + g->border_width + w->bw;
        }
        free(a), free(g), free(p);
    }
    free(t);
}

/* The terminal whose window, or whose application's window, is this. */
static struct win *find_terminal(xcb_window_t id) {
    for (int i = 0; i < nwins; i++)
        if (wins[i].bold_gradient && !wins[i].dead && (wins[i].client == id || wins[i].id == id)) return &wins[i];
    return NULL;
}

static void classify(struct win *w) {
    w->client = client_of(w->id, 0);
    xcb_window_t who = w->client ? w->client : w->id;
    xcb_atom_t t = prop32(who, atoms[A_TYPE]);
    w->glass = w->depth == 32 && class_in(who, glass_classes); /* only see-through windows: their frame has alpha */
    w->bold_gradient = class_in(who, gradient_classes);
    if (w->bold_gradient) { /* a new terminal: the theme may have changed */
        read_palette();
        uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY; /* its pictures coming and going */
        if (!w->client || w->client == w->id) mask |= XCB_EVENT_MASK_PROPERTY_CHANGE; /* what add_win asked for */
        xcb_change_window_attributes(c, w->client ? w->client : w->id, XCB_CW_EVENT_MASK, &mask);
        read_holes(w);
    } else w->nholes = 0;
    if (t == atoms[T_DOCK] || t == atoms[T_DESKTOP] || class_in(who, flat_classes)) w->kind = K_FLAT;
    else if (t == atoms[T_DND]) w->kind = K_NOSHADOW;
    else if (t == atoms[T_MENU] || t == atoms[T_POPUP] || t == atoms[T_DROPDOWN] || t == atoms[T_TOOLTIP] ||
             t == atoms[T_NOTIFICATION] || t == atoms[T_COMBO] || (w->override && !w->client))
        w->kind = K_POPUP; /* i3's frames are override-redirect too, but hold an application */
    else w->kind = K_NORMAL;
}

/* Read the window's bounding shape and split it into the parts that do not touch each other, as the
 * cards of ccard: the gaps between them stay see-through instead of being drawn as black. */
static uint8_t shape_event; /* first event of the SHAPE extension, 0 without it */
static void read_shape(struct win *w) {
    w->npieces = 0;
    if (!shape_event) return;
    xcb_shape_get_rectangles_reply_t *r = xcb_shape_get_rectangles_reply(c, xcb_shape_get_rectangles(c, w->id, XCB_SHAPE_SK_BOUNDING), NULL);
    if (!r) return;
    xcb_rectangle_t *rs = xcb_shape_get_rectangles_rectangles(r);
    int n = xcb_shape_get_rectangles_rectangles_length(r), fw = w->w + 2 * w->bw, fh = w->h + 2 * w->bw;
    int whole = n == 1 && rs[0].x <= -w->bw && rs[0].y <= -w->bw && rs[0].x + rs[0].width >= fw - w->bw &&
                rs[0].y + rs[0].height >= fh - w->bw;
    int np = 0, (*pc)[4] = w->piece; /* boxes as x0, y0, x1, y1 while they grow */
    for (int i = 0; i < n && !whole && np <= MAX_PIECES; i++) {
        int x0 = rs[i].x + w->bw, y0 = rs[i].y + w->bw, x1 = x0 + rs[i].width, y1 = y0 + rs[i].height;
        if (x1 <= x0 || y1 <= y0) continue;
        int k = 0;
        while (k < np && !(x0 <= pc[k][2] && x1 >= pc[k][0] && y0 <= pc[k][3] && y1 >= pc[k][1])) k++;
        if (k == np) {
            if (np == MAX_PIECES) { np++; break; } /* too many: draw it whole */
            pc[np][0] = x0, pc[np][1] = y0, pc[np][2] = x1, pc[np][3] = y1, np++;
            continue;
        }
        if (x0 < pc[k][0]) pc[k][0] = x0;
        if (y0 < pc[k][1]) pc[k][1] = y0;
        if (x1 > pc[k][2]) pc[k][2] = x1;
        if (y1 > pc[k][3]) pc[k][3] = y1;
    }
    free(r);
    if (whole || np > MAX_PIECES) return;
    for (int k = 0; k < np; k++) pc[k][2] -= pc[k][0], pc[k][3] -= pc[k][1];
    w->npieces = np ? np : -1; /* -1: shaped to nothing */
}

static void drop_image(struct win *w) {
    if (w->img.image) trash_image(&w->img); /* it may be in a frame still being drawn */
    for (int k = 0; k < 2; k++)
        if (w->glow[k].image) trash_image(&w->glow[k]);
    if (w->blur.image) trash_image(&w->blur);
    if (w->src) xcb_free_pixmap(c, w->src);
    if (w->copy) xcb_free_pixmap(c, w->copy);
    if (w->gc) xcb_free_gc(c, w->gc);
    w->src = w->copy = w->gc = 0;
}

static void add_win(xcb_window_t id, int at) {
    if (id == overlay || find(id)) return;
    xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, id), NULL);
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, id), NULL);
    if (!a || !g) {
        free(a), free(g);
        return;
    }
    if (nwins == cwins && !(wins = realloc(wins, (size_t)(cwins = cwins ? cwins * 2 : 64) * sizeof *wins))) die("out of memory");
    if (at < 0 || at > nwins) at = nwins;
    memmove(wins + at + 1, wins + at, (size_t)(nwins - at) * sizeof *wins);
    struct win *w = &wins[at];
    nwins++;
    *w = (struct win){.id = id, .x = g->x, .y = g->y, .w = g->width, .h = g->height, .bw = g->border_width,
                      .depth = g->depth, .mapped = a->map_state == XCB_MAP_STATE_VIEWABLE,
                      .override = a->override_redirect, .stale = 1};
    w->ever_mapped = w->mapped;
    if (a->_class == XCB_WINDOW_CLASS_INPUT_ONLY) { /* nothing to draw; X still stacks others relative to it */
        w->ghost = 1, w->stale = 0;
        free(a), free(g);
        return;
    }
    w->damage = xcb_generate_id(c);
    /* one event when it starts changing; each frame takes what changed out of the damage (take_damage).
     * Raw rectangles sent an event for every rectangle drawn, which kept the X server busy: 64 small
     * ones 120 times a second cost it a quarter of a core. */
    xcb_damage_create(c, w->damage, id, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
    w->dregion = xcb_generate_id(c);
    xcb_xfixes_create_region(c, w->dregion, 0, NULL);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(c, id, XCB_CW_EVENT_MASK, &mask);
    if (shape_event) xcb_shape_select_input(c, id, 1);
    if (w->mapped) classify(w), read_shape(w);
    free(a), free(g);
}

static void remove_at(int i, int destroyed) {
    drop_image(&wins[i]);
    if (!destroyed && wins[i].damage) xcb_damage_destroy(c, wins[i].damage); /* a destroyed window takes its damage with it */
    if (wins[i].dregion) xcb_xfixes_destroy_region(c, wins[i].dregion);
    memmove(wins + i, wins + i + 1, (size_t)(nwins - i - 1) * sizeof *wins);
    nwins--;
    changed_all();
}

static void remove_win(xcb_window_t id, int destroyed) {
    struct win *w = find(id);
    if (w) remove_at((int)(w - wins), destroyed);
}

static void restack(xcb_window_t id, xcb_window_t above) { /* put id just over `above` (or at the bottom) */
    struct win *w = find(id);
    if (!w) return;
    struct win keep = *w;
    int i = (int)(w - wins);
    memmove(wins + i, wins + i + 1, (size_t)(nwins - i - 1) * sizeof *wins);
    nwins--;
    int at = 0;
    if (above) {
        struct win *s = find(above);
        at = s ? (int)(s - wins) + 1 : nwins;
    }
    memmove(wins + at + 1, wins + at, (size_t)(nwins - at) * sizeof *wins);
    wins[at] = keep;
    nwins++;
}

/* Wait until the copies asked for so far are on their way to the GPU. A round trip alone is not
 * enough: the X server answers it before it hands its GPU work over, which it does only when it
 * next has nothing to do, so a copy can land after the frame that reads it. With the GPU clocked
 * down after a long idle it often does, and the frame keeps the box as it was before (a packet
 * left behind, a black square) until the whole screen is drawn again. Triggering a fence makes the
 * X server hand the work over first; the GPU then finishes it before it reads the memory. */
static void copies_done(void) {
    if (copy_fence) xcb_sync_trigger_fence(c, copy_fence);
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
    if (copy_fence) xcb_sync_reset_fence(c, copy_fence);
}

/* copies_done() only gets the copies to the GPU: the GPU still runs them alongside ccomp's frame,
 * and Vulkan does not wait for them on memory that is not a swapchain's. A large copy (a window
 * just opened or resized) then often lands after the frame has read the memory, which shows the
 * window with parts missing until they change again. So each frame waits for them, through the
 * fences the kernel keeps on the dma-buf: g's are merged into copy_fences. */
static int copy_fences = -1; /* the copies the next frame must wait for, as one sync file; -1: none */
static void await_copies(struct gpuimg *g) {
    if (!g->fresh) return;
    g->fresh = 0;
    struct dma_buf_export_sync_file ex = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    if (g->dmabuf <= 0 || ioctl(g->dmabuf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) != 0) return;
    if (copy_fences < 0) {
        copy_fences = ex.fd;
        return;
    }
    struct sync_merge_data m = {.name = "ccomp copies", .fd2 = ex.fd};
    if (ioctl(copy_fences, SYNC_IOC_MERGE, &m) == 0) {
        close(copy_fences);
        copy_fences = m.fence;
    }
    close(ex.fd);
}

/* Copy what changed: take it out of the window's damage and copy through it as the clip. The X
 * server does both in order, so whatever is drawn after the copy is new damage and a new event;
 * nothing is lost in between. Returns the request for the region, whose boxes the frame redraws;
 * the reply comes with copies_done()'s, so it costs no extra wait. */
static xcb_xfixes_fetch_region_cookie_t take_damage(struct win *w) {
    xcb_damage_subtract(c, w->damage, XCB_NONE, w->dregion);
    xcb_xfixes_set_gc_clip_region(c, w->gc, w->dregion, (int16_t)w->bw, (int16_t)w->bw); /* damage is inside the border */
    xcb_copy_area(c, w->src, w->copy, w->gc, 0, 0, 0, 0, (uint16_t)(w->w + 2 * w->bw), (uint16_t)(w->h + 2 * w->bw));
    w->changed = 0, w->glow_dirty = 1, w->img.fresh = 1;
    return xcb_xfixes_fetch_region(c, w->dregion);
}

static void blur_under(int from, int x0, int y0, int x1, int y1);

/* The parts of the screen that the copied region changed. */
static void damaged_boxes(struct win *w, xcb_xfixes_fetch_region_cookie_t ck) {
    xcb_xfixes_fetch_region_reply_t *r = xcb_xfixes_fetch_region_reply(c, ck, NULL);
    struct region reg = {0};
    int fw = w->w + 2 * w->bw, fh = w->h + 2 * w->bw;
    if (!r) region_add(&reg, 0, 0, fw, fh);
    else {
        xcb_rectangle_t *rs = xcb_xfixes_fetch_region_rectangles(r);
        for (int k = 0, n = xcb_xfixes_fetch_region_rectangles_length(r); k < n; k++)
            region_add(&reg, rs[k].x + w->bw, rs[k].y + w->bw, rs[k].x + w->bw + rs[k].width, rs[k].y + w->bw + rs[k].height);
        free(r);
    }
    if (!w->mapped) return;
    int g = w->bold_gradient && bloom_strength > 0 ? (int)bloom_radius + 1 : 0; /* its glow reaches past it */
    for (int k = 0; k < reg.n; k++) {
        int *b = reg.b[k];
        redraw_box(w->x + b[0] - g, w->y + b[1] - g, w->x + b[2] + g, w->y + b[3] + g);
        blur_under((int)(w - wins) + 1, w->x + b[0] - g, w->y + b[1] - g, w->x + b[2] + g, w->y + b[3] + g);
    }
}

/* All of it, the first time. */
static void copy_contents(struct win *w) {
    xcb_damage_subtract(c, w->damage, XCB_NONE, XCB_NONE); /* copied now: what it had changed is in this copy */
    xcb_copy_area(c, w->src, w->copy, w->gc, 0, 0, 0, 0, (uint16_t)(w->w + 2 * w->bw), (uint16_t)(w->h + 2 * w->bw));
    w->changed = 0, w->glow_dirty = 1, w->img.fresh = 1;
}

static void ensure_image(struct win *w) {
    if (!w->stale || !w->mapped || w->ghost) return;
    drop_image(w);
    w->stale = 0;
    uint16_t fw = (uint16_t)(w->w + 2 * w->bw), fh = (uint16_t)(w->h + 2 * w->bw);
    if (!fw || !fh) return;
    w->src = xcb_generate_id(c);
    xcb_generic_error_t *e = xcb_request_check(c, xcb_composite_name_window_pixmap_checked(c, w->id, w->src));
    if (e) { /* gone already */
        free(e);
        w->src = 0;
        return;
    }
    if (!make_shared(fw, fh, w->depth, &w->img, &w->copy)) {
        drop_image(w);
        return;
    }
    w->gc = xcb_generate_id(c);
    xcb_create_gc(c, w->gc, w->copy, 0, NULL);
    copy_contents(w);
    redraw_all = 1;
}

static void load_wallpaper(void) {
    xcb_pixmap_t p = prop32(root, atoms[A_ROOTPMAP]);
    if (!p) p = prop32(root, atoms[A_ESETROOT]);
    if (p == wallpaper_pixmap && wallpaper.image) return;
    if (wallpaper.image) {
        trash_image(&wallpaper);
        xcb_free_pixmap(c, wallpaper_copy);
    }
    wallpaper_pixmap = p;
    xcb_get_geometry_reply_t *g = p ? xcb_get_geometry_reply(c, xcb_get_geometry(c, p), NULL) : NULL;
    if (g && make_shared(g->width, g->height, g->depth, &wallpaper, &wallpaper_copy)) {
        xcb_gcontext_t gc = xcb_generate_id(c);
        xcb_create_gc(c, gc, wallpaper_copy, 0, NULL);
        xcb_copy_area(c, p, wallpaper_copy, gc, 0, 0, 0, 0, g->width, g->height);
        xcb_free_gc(c, gc);
        copies_done();
        wallpaper.fresh = 1;
    }
    free(g);
    changed_all();
}

/* ------------------------------------------------------------------------ frames --- */
static void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, uint32_t src_q, uint32_t dst_q,
                    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                    VkAccessFlags2 dst_access) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = src_stage,
                               .srcAccessMask = src_access, .dstStageMask = dst_stage, .dstAccessMask = dst_access,
                               .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = src_q,
                               .dstQueueFamilyIndex = dst_q, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                           .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cmd, &di);
}

/* Imported images belong to the X server between frames: borrow them for the frame, give back after. */
static void borrow(VkCommandBuffer cmd, VkImage img, int back) {
    if (!back)
        barrier(cmd, img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_FOREIGN_EXT,
                qfamily, VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    else
        barrier(cmd, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, qfamily,
                VK_QUEUE_FAMILY_FOREIGN_EXT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_NONE, 0);
}

static int fullscreen(const struct win *w) { return w->x <= 0 && w->y <= 0 && w->x + w->w >= sw && w->y + w->h >= sh; }

static int visible(const struct win *w) {
    int shown = w->mapped || w->anim == AN_HIDE || w->anim == AN_CLOSE; /* fading out is still on screen */
    return shown && w->img.set && w->x < sw && w->y < sh && w->x + w->w + 2 * w->bw > 0 && w->y + w->h + 2 * w->bw > 0;
}

static float anim_time(int anim) {
    return anim == AN_OPEN ? open_time : anim == AN_CLOSE ? close_time : anim == AN_SHOW ? show_time
         : anim == AN_HIDE ? hide_time : anim == AN_MOVE ? move_time : 0;
}

/* Where window w is drawn now and how opaque: its own rectangle, or partway through an animation. */
static void placement(const struct win *w, double t_now, float rect[4], float *opacity) {
    rect[0] = (float)w->x, rect[1] = (float)w->y, rect[2] = (float)(w->w + 2 * w->bw), rect[3] = (float)(w->h + 2 * w->bw);
    *opacity = 1;
    float dur = anim_time(w->anim);
    if (!w->anim || dur <= 0) return;
    float t = (float)((t_now - w->anim_start) / dur);
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    float e = 1 - (1 - t) * (1 - t) * (1 - t); /* eases out */
    float scale = 1;
    switch (w->anim) {
    case AN_OPEN: scale = open_scale + (1 - open_scale) * e, *opacity = e; break;
    case AN_CLOSE: scale = 1 - (1 - open_scale) * e, *opacity = w->from_opacity * (1 - e); break;
    case AN_SHOW: *opacity = e; break;
    case AN_HIDE: *opacity = w->from_opacity * (1 - e); break;
    case AN_MOVE:
        for (int k = 0; k < 4; k++) rect[k] = w->from[k] + (rect[k] - w->from[k]) * e;
        break;
    }
    if (scale != 1) { /* about the centre */
        rect[0] += rect[2] * (1 - scale) / 2, rect[1] += rect[3] * (1 - scale) / 2;
        rect[2] *= scale, rect[3] *= scale;
    }
}

static void start_anim(struct win *w, int anim) {
    float rect[4], op;
    placement(w, now(), rect, &op);
    if (anim == AN_MOVE) memcpy(w->from, rect, sizeof rect);
    w->from_opacity = op;
    w->anim = w->kind == K_NORMAL && !unredirected && anim_time(anim) > 0 ? anim : AN_NONE;
    w->anim_start = now();
    changed_all();
}

/* Set while a window of gradient_classes is drawn: its bold text (drawn in bold_color) gets the
 * text gradient, lighter at the top of each line and darker at the bottom; bloom while its glow is. */
static float bold_marker[4], bold_grad[4], bloom[4];
static uint32_t bold_colors[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u}; /* ~0: none */

/* The bright colours from gradient_palette (Alacritty's [colors.bright]): coloured bold text is drawn
 * in them. One equal to the text colour or to a normal colour is left out, as plain text uses it
 * too, and so is bright black: programs use it as plain grey for borders and dim text (yazi's
 * "darkgray"), where a gradient breaks box-drawing lines up cell by cell. Read again when the
 * file has changed. */
static void read_palette(void) {
    static time_t seen;
    struct stat st;
    char path[1024];
    config_path(gradient_palette, path, sizeof path);
    if (!path[0] || stat(path, &st) != 0 || st.st_mtime == seen) return;
    seen = st.st_mtime;
    FILE *f = fopen(path, "r");
    if (!f) return;
    uint32_t bright[16], plain[24];
    int nb = 0, np = 0;
    char line[256], section[64] = "";
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (line[0] == '[') sscanf(line, "[%63[^]]", section);
        else if (hash && strchr(line, '=')) {
            uint32_t col = (uint32_t)strtoul(hash + 1, NULL, 16);
            if (!strcmp(section, "colors.bright")) { if (nb < 16 && !strstr(line, "black")) bright[nb++] = col; }
            else if ((!strcmp(section, "colors.normal") || (!strcmp(section, "colors.primary") && strstr(line, "foreground"))) && np < 24)
                plain[np++] = col;
        }
    }
    fclose(f);
    int n = 0;
    for (int i = 0; i < nb && n < 8; i++) {
        int clash = 0;
        for (int k = 0; k < np; k++) clash |= bright[i] == plain[k];
        if (!clash) bold_colors[n++] = bright[i];
    }
    while (n < 8) bold_colors[n++] = ~0u;
}

/* uv: the part of the image to draw, as x, y, w, h in 0..1; NULL for all of it */
static void draw_quad(VkCommandBuffer cmd, const struct gpuimg *g, float x, float y, float w, float h, float r, float dim,
                      float shadow, float opacity, const float *uv, float border) {
    struct push p = {.rect = {x, y, w, h}, .screen = {(float)sw, (float)sh}, .radius = r, .dim = dim, .shadow = shadow,
                     .border = border,
                     .sigma = shadow_sigma, .shadow_off = {shadow_dx, shadow_dy}, .opacity = opacity,
                     .shadow_color = {glow[0], glow[1], glow[2], 1},
                     .margin = shadow > 0 ? 3 * shadow_sigma + (shadow_dx > shadow_dy ? shadow_dx : shadow_dy) + 2 : 1,
                     .uv = {0, 0, 1, 1}};
    if (uv) memcpy(p.uv, uv, sizeof p.uv);
    memcpy(p.marker, bold_marker, sizeof p.marker);
    memcpy(p.grad, bold_grad, sizeof p.grad);
    memcpy(p.bold_colors, bold_colors, sizeof p.bold_colors);
    memcpy(p.bloom, bloom, sizeof p.bloom);
    memcpy(p.border_grad, border_grad, sizeof p.border_grad);
    if (p.margin < 0) p.margin = -p.margin;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &g->set, 0, NULL);
    vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    vkCmdDraw(cmd, 6, 1, 0, 0);
}

static double render_cpu; /* CPU seconds spent drawing, for CCOMP_DEBUG */

static double cpu_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

enum { GLASS_MARGIN = 48 }; /* how far past a glass window the blur reads */
/* Blurring again only around a change: the passes spread it ~50 px (more than GLASS_MARGIN once
 * the smaller levels round their edges), so what is kept is twice that around it, and what is read
 * twice that again, the blur being wrong near the edges of what it read. */
enum { STALE_SPREAD = 2 * GLASS_MARGIN, STALE_READ = 4 * GLASS_MARGIN + 16 };

static void begin_screen(VkCommandBuffer cmd, uint32_t idx, VkRect2D box, int clear) {
    VkRenderingAttachmentInfo att = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = sc_views[idx],
                                     .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = {.color = {{0, 0, 0, 1}}}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = box, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &att};
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    VkViewport vp = {0, 0, (float)sw, (float)sh, 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &box); /* nothing is drawn outside the box */
}

static void everything_barrier(VkCommandBuffer cmd) { /* one pass's writes before the next one's reads */
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cmd, &di);
}

/* Blur what is on the screen so far around (x0,y0)-(x1,y1) into level 1 and keep `part` of it (x0, y0,
 * x1, y1 on the screen; NULL: all of it) in `keep`, made the size of level 1 if it is not. The blur
 * near the edges of what it read is not right, so `part` must stay GLASS_MARGIN inside them. Then go
 * on drawing the screen. */
static void blur_behind(VkCommandBuffer cmd, uint32_t idx, VkRect2D box, int x0, int y0, int x1, int y1, struct gpuimg *keep,
                        const int *part) {
    int levels = glass_levels < 1 ? 1 : glass_levels > MAX_LEVELS - 1 ? MAX_LEVELS - 1 : glass_levels;
    x0 = x0 < 0 ? 0 : x0 & ~15, y0 = y0 < 0 ? 0 : y0 & ~15; /* on whole pixels of every level */
    x1 = x1 > sw ? sw : x1, y1 = y1 > sh ? sh : y1;
    if (x1 - x0 < 32 || y1 - y0 < 32) return;
    for (int k = 1; k <= levels; k++)
        if (!level[k].set) return; /* make_levels found no room: no glass */
    vkCmdEndRendering(cmd);
    barrier(cmd, sc_images[idx], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    for (int k = 1; k <= levels; k++) /* what they held is not needed */
        barrier(cmd, level[k].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, 0,
                VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .srcOffsets = {{x0, y0, 0}, {x1, y1, 1}},
                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .dstOffsets = {{x0 / 2, y0 / 2, 0}, {x1 / 2, y1 / 2, 1}}};
    vkCmdBlitImage(cmd, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, level[1].image, VK_IMAGE_LAYOUT_GENERAL, 1,
                   &blit, VK_FILTER_LINEAR);
    barrier(cmd, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    /* down to the smallest level and back up, each pass spreading it a little */
    for (int step = 0; step < 2 * (levels - 1); step++) {
        int down = step < levels - 1, from = down ? 1 + step : levels - (step - (levels - 1));
        int to = down ? from + 1 : from - 1;
        everything_barrier(cmd);
        VkRect2D area = {{x0 >> to, y0 >> to}, {(uint32_t)((x1 - x0) >> to), (uint32_t)((y1 - y0) >> to)}};
        VkRenderingAttachmentInfo att = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = level[to].view,
                                         .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                         .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &att};
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, blur_pipe);
        VkViewport vp = {0, 0, (float)level[to].w, (float)level[to].h, 0, 1};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &area);
        struct push p = {.rect = {(float)area.offset.x, (float)area.offset.y, (float)area.extent.width, (float)area.extent.height},
                         .screen = {(float)level[to].w, (float)level[to].h}, .radius = glass_spread, .dim = down ? 0.0f : 1.0f,
                         .shadow_off = {1.0f / (float)level[from].w, 1.0f / (float)level[from].h},
                         .opacity = down ? 2.0f : 0.5f};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &level[from].set, 0, NULL);
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(cmd, 6, 1, 0, 0);
        vkCmdEndRendering(cmd);
    }
    everything_barrier(cmd);
    if (keep->w != level[1].w || keep->h != level[1].h) {
        if (keep->image) trash_image(keep);
        if (!make_target(keep, level[1].w, level[1].h)) { /* no glass this frame; the next one tries again */
            begin_screen(cmd, idx, box, 0);
            return;
        }
        barrier(cmd, keep->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    int cx0 = part && part[0] > x0 ? part[0] : x0, cy0 = part && part[1] > y0 ? part[1] : y0;
    int cx1 = part && part[2] < x1 ? part[2] : x1, cy1 = part && part[3] < y1 ? part[3] : y1;
    if (cx1 / 2 > cx0 / 2 && cy1 / 2 > cy0 / 2) {
        VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffset = {cx0 / 2, cy0 / 2, 0},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffset = {cx0 / 2, cy0 / 2, 0},
                          .extent = {(uint32_t)(cx1 / 2 - cx0 / 2), (uint32_t)(cy1 / 2 - cy0 / 2), 1}};
        vkCmdCopyImage(cmd, level[1].image, VK_IMAGE_LAYOUT_GENERAL, keep->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    }
    everything_barrier(cmd);
    begin_screen(cmd, idx, box, 0);
}

/* A terminal's glow, made again only when what it shows has changed: its bright pixels at half size
 * (thin strokes are kept, not averaged away), then blurred across and down. Drawn over the window
 * each frame, it costs one sample a pixel; see-through terminals redraw whenever what is behind
 * them moves, and then the glow is only reused. */
static void make_glow(VkCommandBuffer cmd, struct win *w) {
    int gw = (w->img.w + 1) / 2, gh = (w->img.h + 1) / 2;
    if (w->glow[0].w != gw || w->glow[0].h != gh || !w->glow[1].set) {
        int ok = 1;
        for (int k = 0; k < 2; k++) {
            if (w->glow[k].image) trash_image(&w->glow[k]);
            ok = ok && make_target(&w->glow[k], gw, gh);
        }
        if (!ok) { /* no glow for now (glow[0].set is 0, so none is drawn); tried again next frame */
            for (int k = 0; k < 2; k++)
                if (w->glow[k].image) trash_image(&w->glow[k]);
            w->glow_dirty = 0;
            return;
        }
    }
    for (int k = 0; k < 2; k++) /* what they held is not needed; a frame still drawing with it goes first */
        barrier(cmd, w->glow[k].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, 0, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    float spread = bloom_radius / 4;          /* the Gaussian's sigma, in half-size pixels */
    float step = spread / 2 > 1 ? spread / 2 : 1; /* nine taps, four each way, reach two sigmas */
    const struct gpuimg *from[3] = {&w->img, &w->glow[0], &w->glow[1]}, *to[3] = {&w->glow[0], &w->glow[1], &w->glow[0]};
    VkRect2D area = {{0, 0}, {(uint32_t)gw, (uint32_t)gh}};
    for (int pass = 0; pass < 3; pass++) { /* bright pixels, across, down */
        if (pass) everything_barrier(cmd);
        VkRenderingAttachmentInfo att = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = to[pass]->view,
                                         .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                         .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &att};
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloom_pipe);
        VkViewport vp = {0, 0, (float)gw, (float)gh, 0, 1};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &area);
        struct push p = {.rect = {0, 0, (float)gw, (float)gh}, .screen = {(float)gw, (float)gh}, .dim = pass ? 1.0f : 0.0f,
                         .sigma = spread / step, .shadow_off = {pass == 1 ? step / (float)gw : 0, pass == 2 ? step / (float)gh : 0},
                         .bloom = {bloom_strength, bloom_radius, bloom_threshold, 0}};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &from[pass]->set, 0, NULL);
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(cmd, 6, 1, 0, 0);
        if (!pass && w->nholes) { /* pictures inside it give no light */
            VkClearAttachment black = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .clearValue = {.color = {{0, 0, 0, 1}}}};
            VkClearRect holes[MAX_HOLES];
            int n = 0;
            for (int k = 0; k < w->nholes; k++) {
                const int *h = w->hole[k]; /* at half size, rounded outwards */
                int x0 = h[0] < 0 ? 0 : h[0] / 2, y0 = h[1] < 0 ? 0 : h[1] / 2;
                int x1 = (h[2] + 1) / 2 > gw ? gw : (h[2] + 1) / 2, y1 = (h[3] + 1) / 2 > gh ? gh : (h[3] + 1) / 2;
                if (x1 > x0 && y1 > y0)
                    holes[n++] = (VkClearRect){{{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, 1};
            }
            if (n) vkCmdClearAttachments(cmd, 1, &black, (uint32_t)n, holes);
        }
        vkCmdEndRendering(cmd);
    }
    everything_barrier(cmd);
    w->glow_dirty = 0;
}

/* What is under the glass windows from wins[from] up changed in (x0,y0)-(x1,y1): that part of their
 * blurs is stale. */
static void blur_under(int from, int x0, int y0, int x1, int y1) {
    for (int j = from; j < nwins; j++) {
        struct win *g = &wins[j];
        int m = GLASS_MARGIN, gx0 = g->x - m, gy0 = g->y - m, gx1 = g->x + g->w + 2 * g->bw + m, gy1 = g->y + g->h + 2 * g->bw + m;
        if (!g->glass || gx0 >= x1 || gy0 >= y1 || gx1 <= x0 || gy1 <= y0) continue;
        int *b = g->blur_stale, a0 = x0 > gx0 ? x0 : gx0, b0 = y0 > gy0 ? y0 : gy0, a1 = x1 < gx1 ? x1 : gx1, b1 = y1 < gy1 ? y1 : gy1;
        if (b[2] <= b[0]) b[0] = a0, b[1] = b0, b[2] = a1, b[3] = b1;
        else {
            if (a0 < b[0]) b[0] = a0;
            if (b0 < b[1]) b[1] = b0;
            if (a1 > b[2]) b[2] = a1;
            if (b1 > b[3]) b[3] = b1;
        }
    }
}

/* ------------------------------------------------------------------------ e-ink --- */
static int eink_on; /* the root's _CCOMP_EINK */
static struct {
    struct gpuimg scene; /* the frame, copied out of the swapchain */
    struct gpuimg panel; /* what the panel shows, kept from frame to frame */
    struct gpuimg shown; /* the frame as e-ink, copied back */
    VkDescriptorSet set;
    VkFormat format; /* the swapchain's, which scene is made in */
    int fresh;       /* panel holds nothing yet, or a full refresh: start it from the picture */
} eink;
static double eink_last;    /* when it last drew */
static double eink_flashed; /* when a full refresh began; 0: none going on */
static double eink_changed; /* when something on the screen last changed */
static int eink_settling;   /* pixels are still on their way to their new levels: draw again, though nothing changed */
enum { FLASH_MS = 120 };    /* each half of the refresh flash: inverted, then blank */

static void eink_free(void) {
    vkDeviceWaitIdle(dev);
    if (eink.set) vkFreeDescriptorSets(dev, pool, 1, &eink.set);
    gpuimg_free(&eink.scene), gpuimg_free(&eink.panel), gpuimg_free(&eink.shown);
    memset(&eink, 0, sizeof eink);
}

/* Its images, for the current screen; 0 if there is no room for them. */
static int eink_make(void) {
    eink_free();
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &eink_set_layout};
    VkDescriptorSet set;
    if (!make_image(&eink.scene, sw, sh, sc_format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
        !make_image(&eink.panel, sw, sh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT) ||
        !make_image(&eink.shown, sw, sh, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) {
        eink_free();
        return 0;
    }
    eink.set = set, eink.format = sc_format, eink.fresh = 1;
    VkDescriptorImageInfo dii[3] = {{.imageView = eink.scene.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
                                    {.imageView = eink.panel.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
                                    {.imageView = eink.shown.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wds[3];
    for (int i = 0; i < 3; i++)
        wds[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = eink.set, .dstBinding = (uint32_t)i,
                                        .descriptorCount = 1, .pImageInfo = &dii[i],
                                        .descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    vkUpdateDescriptorSets(dev, 3, wds, 0, NULL);
    return 1;
}

/* The frame drawn into swapchain image idx, redrawn as e-ink: copied out, through eink.comp, and
 * copied back. Leaves the image in TRANSFER_DST_OPTIMAL. */
static void eink_draw(VkCommandBuffer cmd, uint32_t idx, double t_now) {
    VkImageCopy whole = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
    const uint32_t ig = VK_QUEUE_FAMILY_IGNORED;
    barrier(cmd, sc_images[idx], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ig, ig,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
    /* what scene and shown held is not needed, once the last frame is done with them */
    barrier(cmd, eink.scene.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyImage(cmd, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, eink.scene.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
    barrier(cmd, eink.scene.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(cmd, eink.panel.image, eink.fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ig, ig,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    barrier(cmd, eink.shown.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    /* how far along things are: the pixels' change and the ghosts' fading go by time, not frames */
    float dt = eink_last > 0 && t_now - eink_last < 1 ? (float)(t_now - eink_last) : 1;
    eink_last = t_now;
    double since = eink_flashed > 0 ? (t_now - eink_flashed) * 1000 : 1e9;
    int flash = since < FLASH_MS ? 1 : since < 2 * FLASH_MS ? 2 : 0;
    if (!flash) eink_flashed = 0;
    struct eink_push p = {
        .paper = {(eink_paper >> 16 & 255) / 255.0f, (eink_paper >> 8 & 255) / 255.0f, (eink_paper & 255) / 255.0f, eink_grain},
        .ink = {(eink_ink >> 16 & 255) / 255.0f, (eink_ink >> 8 & 255) / 255.0f, (eink_ink & 255) / 255.0f, eink_color},
        .tone = {eink_contrast, eink_gamma, (float)eink_levels, eink_ghost},
        .step = {eink_response > 0 ? 1 - expf(-dt / eink_response) : 1, eink_ghost_fade > 0 ? 1 - expf(-dt / eink_ghost_fade) : 1,
                 (float)flash, eink_invert ? 1.0f : 0.0f},
        .size = {sw, sh}, .swap = sc_format == VK_FORMAT_B8G8R8A8_UNORM, .fresh = eink.fresh || flash};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, eink_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, eink_layout, 0, 1, &eink.set, 0, NULL);
    vkCmdPushConstants(cmd, eink_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vkCmdDispatch(cmd, (uint32_t)(sw + 15) / 16, (uint32_t)(sh + 15) / 16, 1);
    eink.fresh = 0;

    barrier(cmd, eink.shown.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(cmd, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ig, ig,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    /* RGBA into BGRA byte for byte: the shader wrote the channels in the screen's order */
    vkCmdCopyImage(cmd, eink.shown.image, VK_IMAGE_LAYOUT_GENERAL, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
}

/* A full refresh: the flash, and a panel with no ghosts. */
static void eink_refresh(void) {
    if (!eink_on) return;
    eink.fresh = 1;
    eink_flashed = eink_flash ? now() : 0;
    changed_all();
}

/* _CCOMP_EINK changed. Its images are made at the next frame, and freed as soon as it is off. */
static void eink_switch(int on) {
    if (on && !can_eink) {
        fprintf(stderr, "ccomp: e-ink needs a screen that can be copied to and from, in 8-bit RGBA or BGRA\n");
        on = 0;
    }
    if (on == eink_on) return;
    eink_on = on;
    if (on) eink_refresh();
    else eink_free(), eink_settling = 0, changed_all();
}

/* Each frame buffer of the swapchain still shows what it was last drawn with. What changed since:
 * the boxes of the frames drawn after it, kept for a while. */
enum { HISTORY = 16 };
static struct {
    int all;
    struct region reg;
} history[HISTORY];

static void render(void) {
    /* the last frame on the screen first: frames never queue up behind it, and the windows' contents
     * are copied as late as they can be */
    if (wait_present && presented) wait_present(dev, swapchain, presented, 100 * 1000000ull);
    double cpu0 = cpu_now();
    /* animations that have run their course */
    double t_now = now();
    for (int i = nwins - 1; i >= 0; i--) {
        struct win *w = &wins[i];
        if (!w->anim || t_now - w->anim_start < anim_time(w->anim)) continue;
        int was = w->anim;
        w->anim = AN_NONE;
        redraw_all = 1; /* its last frame: every buffer must lose the half-faded picture */
        if (was == AN_CLOSE) remove_at(i, 1);
        else if (was == AN_HIDE && !w->mapped) drop_image(w);
    }
    int copied = 0, animating = 0, ntaken = 0;
    static int *taken;
    static xcb_xfixes_fetch_region_cookie_t *cookies;
    static int ctaken;
    if (ctaken < nwins) {
        ctaken = nwins * 2;
        taken = realloc(taken, ctaken * sizeof *taken), cookies = realloc(cookies, ctaken * sizeof *cookies);
        if (!taken || !cookies) die("out of memory");
    }
    for (int i = 0; i < nwins; i++) {
        struct win *w = &wins[i];
        animating |= w->anim != AN_NONE;
        int had = w->img.image != VK_NULL_HANDLE;
        ensure_image(w);
        if (!had && w->img.image) copied = 1; /* its first copy must be done before it is drawn */
        if (w->changed && w->img.image) taken[ntaken] = i, cookies[ntaken++] = take_damage(w), copied = 1;
    }
    if (copied) copies_done(); /* the X server has done the copies before the GPU reads them */
    for (int k = 0; k < ntaken; k++) damaged_boxes(&wins[taken[k]], cookies[k]);
    await_copies(&wallpaper);
    for (int i = 0; i < nwins; i++) await_copies(&wins[i].img);
    xcb_flush(c);
    int inked = eink_on && can_eink; /* e-ink redraws every pixel, from the whole frame */
    if (animating || !partial_redraw || inked) redraw_all = 1;
    if (redraw_all) blur_under(0, 0, 0, sw, sh); /* anything may have moved */
    if (!redraw_all) {
        region_clip(&pending);
        if (!pending.n) { /* nothing visible changed */
            render_cpu += cpu_now() - cpu0;
            return;
        }
        /* where what is under a glass window changed, its blur changes up to STALE_SPREAD away, which
         * changes what the glass above it sees in turn; to blur that again, all that the blur reads
         * there must be drawn again too */
        for (int i = 0; i < nwins && can_blur; i++) {
            struct win *w = &wins[i];
            if (!w->glass || !visible(w)) continue;
            int *b = w->blur_stale;
            if (!w->blur.image) blur_under(i, w->x, w->y, w->x + w->w + 2 * w->bw, w->y + w->h + 2 * w->bw);
            if (b[2] <= b[0]) continue;
            int r = STALE_READ, sp = STALE_SPREAD;
            redraw_box(b[0] - r, b[1] - r, b[2] + r, b[3] + r);
            blur_under(i + 1, b[0] - sp, b[1] - sp, b[2] + sp, b[3] + sp);
        }
        region_clip(&pending);
    }
    /* e-ink's images, made once it is on and again when the screen changes */
    if (inked && (eink.scene.w != sw || eink.scene.h != sh || eink.format != sc_format) && !eink_make()) {
        fprintf(stderr, "ccomp: no room for e-ink's images; e-ink is off\n");
        eink_on = inked = 0;
    }
    long frame = ++frames_drawn;
    history[frame % HISTORY].all = redraw_all;
    history[frame % HISTORY].reg = pending;
    redraw_all = 0, pending.n = 0;

    VkCommandBuffer cmd = frames[frame_no].cmd;
    VK(vkWaitForFences(dev, 1, &frames[frame_no].fence, VK_TRUE, UINT64_MAX));
    empty_trash(frame - FRAMES); /* every frame before this slot's last one is finished */
    uint32_t idx;
    VkResult ar = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, frames[frame_no].acquired, VK_NULL_HANDLE, &idx);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
        vkDeviceWaitIdle(dev);
        create_swapchain();
        changed_all();
        return;
    }
    /* what this buffer needs redrawn: everything that changed since it was last drawn */
    int all = !sc_drawn[idx] || frame - sc_drawn[idx] >= HISTORY;
    struct region need = {0};
    for (long f = sc_drawn[idx] + 1; !all && f <= frame; f++) {
        all |= history[f % HISTORY].all;
        for (int k = 0; k < history[f % HISTORY].reg.n; k++) {
            const int *b = history[f % HISTORY].reg.b[k];
            region_add(&need, b[0], b[1], b[2], b[3]);
        }
    }
    if (all) need.n = 1, need.b[0][0] = need.b[0][1] = 0, need.b[0][2] = sw, need.b[0][3] = sh;
    int bx0 = sw, by0 = sh, bx1 = 0, by1 = 0; /* the box round all of it */
    for (int k = 0; k < need.n; k++) {
        if (need.b[k][0] < bx0) bx0 = need.b[k][0];
        if (need.b[k][1] < by0) by0 = need.b[k][1];
        if (need.b[k][2] > bx1) bx1 = need.b[k][2];
        if (need.b[k][3] > by1) by1 = need.b[k][3];
    }
    if (bx1 <= bx0 || by1 <= by0) bx0 = by0 = 0, bx1 = by1 = 1; /* a buffer already up to date */
    sc_drawn[idx] = frame;
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) die("cannot get a frame to draw into");
    VK(vkResetFences(dev, 1, &frames[frame_no].fence));
    VK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(cmd, &bi));

    if (wallpaper.image) borrow(cmd, wallpaper.image, 0);
    for (int i = 0; i < nwins; i++)
        if (visible(&wins[i])) borrow(cmd, wins[i].img.image, 0);
    for (int i = 0; i < nwins && bloom_strength > 0; i++) /* glows of terminals whose text changed */
        if (wins[i].bold_gradient && visible(&wins[i]) && (wins[i].glow_dirty || !wins[i].glow[0].image))
            make_glow(cmd, &wins[i]);
    /* keep what the buffer shows unless all of it is redrawn */
    barrier(cmd, sc_images[idx], all ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkRect2D box = {{bx0, by0}, {(uint32_t)(bx1 - bx0), (uint32_t)(by1 - by0)}};
    begin_screen(cmd, idx, box, all);

    VkRect2D part[MAX_BOXES]; /* each box of it, as a scissor */
    for (int k = 0; k < need.n; k++)
        part[k] = (VkRect2D){{need.b[k][0], need.b[k][1]}, {(uint32_t)(need.b[k][2] - need.b[k][0]), (uint32_t)(need.b[k][3] - need.b[k][1])}};
    for (int k = 0; k < need.n; k++) {
        vkCmdSetScissor(cmd, 0, 1, &part[k]);
        if (wallpaper.image) {
            draw_quad(cmd, &wallpaper, 0, 0, (float)wallpaper.w, (float)wallpaper.h, 0, 0, 0, 1, NULL, 0);
        } else if (!all) {
            VkClearAttachment ca = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color = {{0, 0, 0, 1}}}};
            VkClearRect cr = {part[k], 0, 1};
            vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
        }
    }
    float reach = 3 * shadow_sigma + 4 + (shadow_dx > shadow_dy ? shadow_dx : shadow_dy); /* how far a glow reaches */
    if (reach < 0) reach = -reach;
    for (int i = 0; i < nwins; i++) {
        struct win *w = &wins[i];
        if (!visible(w)) continue;
        int on[MAX_BOXES], non = 0; /* the boxes it reaches into */
        for (int k = 0; k < need.n; k++)
            if (!(w->x - reach >= need.b[k][2] || w->y - reach >= need.b[k][3] || w->x + w->w + 2 * w->bw + reach <= need.b[k][0] ||
                  w->y + w->h + 2 * w->bw + reach <= need.b[k][1]))
                on[non++] = k;
        if (!non) continue; /* nothing of it to redraw */
        int full = fullscreen(w), flat = w->kind == K_FLAT || full;
        float r = flat || w->kind == K_NOSHADOW ? 0 : w->kind == K_POPUP ? popup_radius : radius;
        float shadow = flat || w->kind == K_NOSHADOW ? 0 : shadow_opacity;
        if (w->kind == K_NORMAL && w->client != active) shadow *= inactive_shadow; /* the focused window glows most */
        float dim = w->kind == K_NORMAL && !full && w->client != active ? inactive_dim : 0;
        float rect[4], opacity;
        placement(w, t_now, rect, &opacity);
        if (w->glass && can_blur) { /* stained glass: the blurred picture of what is under it so far */
            int m = GLASS_MARGIN, *b = w->blur_stale;
            if (!w->blur.image || w->anim) /* all of it, where it is drawn now */
                blur_behind(cmd, idx, box, (int)rect[0] - m, (int)rect[1] - m, (int)(rect[0] + rect[2]) + m,
                            (int)(rect[1] + rect[3]) + m, &w->blur, NULL);
            else if (b[2] > b[0]) { /* only around what changed: that, and as far as a change spreads */
                int rd = STALE_READ, sp = STALE_SPREAD, keep[4] = {b[0] - sp, b[1] - sp, b[2] + sp, b[3] + sp};
                blur_behind(cmd, idx, box, b[0] - rd, b[1] - rd, b[2] + rd, b[3] + rd, &w->blur, keep);
            }
            b[0] = b[1] = b[2] = b[3] = 0;
        }
        float sx = rect[2] / (float)(w->w + 2 * w->bw), sy = rect[3] / (float)(w->h + 2 * w->bw); /* scaled if animating */
        bold_marker[3] = w->bold_gradient ? 1 : 0;
        border_grad[3] = w->kind == K_NORMAL && w->client == active && border_color[0] ? 1 : 0;
        if (w->bold_gradient) {
            for (int k = 0; k < 3; k++) bold_marker[k] = (float)(bold_color >> (16 - 8 * k) & 255) / 255.0f;
            bold_grad[0] = (float)gradient_line, bold_grad[1] = (float)(gradient_first + w->bw);
            bold_grad[2] = gradient_top / 100.0f, bold_grad[3] = gradient_bottom / 100.0f;
        }
        for (int j = 0; j < non; j++) { /* the same in each box it reaches into */
            vkCmdSetScissor(cmd, 0, 1, &part[on[j]]);
            if (w->glass && can_blur && w->blur.set) { /* none when the window is too small to blur */
                /* flat windows and popups draw their own corners; their glass is rounded to match (cbar, ccard, cmenu) */
                float gr = (flat || w->kind == K_POPUP) && !full ? glass_flat_radius : r; /* cmenu rounds its own too */
                if (gr > rect[3] / 2) gr = rect[3] / 2;
                struct push p = {.rect = {rect[0], rect[1], rect[2], rect[3]}, .screen = {(float)sw, (float)sh}, .radius = gr,
                                 .dim = glass_brightness, .sigma = glass_saturation, .opacity = opacity, .margin = 1,
                                 .shadow_color = {(glass_tint >> 16 & 255) / 255.0f, (glass_tint >> 8 & 255) / 255.0f,
                                                  (glass_tint & 255) / 255.0f, glass_tint_amount}};
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, glass_pipe);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &w->blur.set, 0, NULL);
                vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
                vkCmdDraw(cmd, 6, 1, 0, 0);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            }
            if (!w->npieces)
                draw_quad(cmd, &w->img, rect[0], rect[1], rect[2], rect[3], r, dim, shadow, opacity, NULL,
                          w->kind == K_NORMAL && !full ? border_width * sx : 0);
            for (int k = 0; k < w->npieces; k++) {
                const int *pc = w->piece[k];
                float uv[4] = {(float)pc[0] / (float)(w->w + 2 * w->bw), (float)pc[1] / (float)(w->h + 2 * w->bw),
                               (float)pc[2] / (float)(w->w + 2 * w->bw), (float)pc[3] / (float)(w->h + 2 * w->bw)};
                draw_quad(cmd, &w->img, rect[0] + pc[0] * sx, rect[1] + pc[1] * sy, pc[2] * sx, pc[3] * sy, r, dim, shadow,
                          opacity, uv, 0);
            }
            if (w->glow[0].set && bloom_strength > 0) { /* its glow, added over it */
                float uv[4] = {0, 0, (float)w->img.w / (float)(2 * w->glow[0].w), (float)w->img.h / (float)(2 * w->glow[0].h)};
                bloom[0] = bloom_strength, bloom[3] = 1;
                draw_quad(cmd, &w->glow[0], rect[0], rect[1], rect[2], rect[3], r, dim, 0, opacity, uv, 0);
                bloom[3] = 0;
            }
        }
    }
    bold_marker[3] = 0;
    vkCmdEndRendering(cmd);

    if (inked) eink_draw(cmd, idx, t_now);
    barrier(cmd, sc_images[idx], inked ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            inked ? VK_PIPELINE_STAGE_2_TRANSFER_BIT : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            inked ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
    if (wallpaper.image) borrow(cmd, wallpaper.image, 1);
    for (int i = 0; i < nwins; i++)
        if (visible(&wins[i])) borrow(cmd, wins[i].img.image, 1);
    VK(vkEndCommandBuffer(cmd));

    VkPipelineStageFlags wait[2] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
    VkSemaphore waits[2] = {frames[frame_no].acquired, frames[frame_no].copied};
    uint32_t nwait = 1;
    if (copy_fences >= 0) { /* the semaphore takes the sync file, for this one wait */
        VkImportSemaphoreFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                                          .semaphore = frames[frame_no].copied, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                                          .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, .fd = copy_fences};
        if (import_semaphore_fd(dev, &imp) == VK_SUCCESS) nwait = 2;
        else close(copy_fences);
        copy_fences = -1;
    }
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = nwait,
                       .pWaitSemaphores = waits, .pWaitDstStageMask = wait,
                       .commandBufferCount = 1, .pCommandBuffers = &cmd, .signalSemaphoreCount = 1,
                       .pSignalSemaphores = &sc_done[idx]};
    VK(vkQueueSubmit(queue, 1, &si, frames[frame_no].fence));
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &sc_done[idx], .swapchainCount = 1, .pSwapchains = &swapchain,
                           .pImageIndices = &idx};
    uint64_t id = (uint64_t)frame;
    VkPresentIdKHR ids = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id};
    if (wait_present) pi.pNext = &ids;
    VkResult pr = vkQueuePresentKHR(queue, &pi);
    if (wait_present && (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR)) presented = id;
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) {
        vkDeviceWaitIdle(dev);
        create_swapchain();
    }
    frame_no = (frame_no + 1) % FRAMES;
    if (animating) dirty = 1; /* the next frame moves them on */
    /* e-ink's pixels are still changing a while after the screen did, and a refresh flashes */
    eink_settling = inked && ((eink_response > 0 && t_now - eink_changed < 5 * eink_response) || eink_flashed > 0);
    render_cpu += cpu_now() - cpu0;
}

/* The ordinary window highest up: what decides whether the screen can show it directly. Popups,
 * notifications and bars above it don't count: the X server draws those itself while compositing
 * is off, so a notification over a game doesn't switch compositing on and off again (a see-through
 * one shows its corners black meanwhile). */
static struct win *top_window(void) {
    for (int i = nwins - 1; i >= 0; i--)
        if (wins[i].mapped && !wins[i].dead && !wins[i].ghost && wins[i].kind == K_NORMAL) return &wins[i];
    return NULL;
}

/* With a fullscreen window on top, stop compositing and let the screen show it directly; take
 * over again when that changes. */
static void check_fullscreen(void) {
    if (!unredirect_fullscreen) return;
    struct win *top = top_window();
    int want = !(eink_on && can_eink) && top && top->depth != 32 && fullscreen(top); /* e-ink must see it */
    if (want == unredirected) return;
    vkDeviceWaitIdle(dev);
    unredirected = want;
    if (getenv("CCOMP_DEBUG")) fprintf(stderr, "ccomp: %s\n", want ? "fullscreen window on top: shown directly" : "compositing again");
    if (want) {
        xcb_composite_unredirect_subwindows(c, root, XCB_COMPOSITE_REDIRECT_MANUAL);
        xcb_unmap_window(c, overlay);
        for (int i = nwins - 1; i >= 0; i--) {
            if (wins[i].dead) {
                remove_at(i, 1);
                continue;
            }
            wins[i].anim = AN_NONE;
            drop_image(&wins[i]); /* their pixmaps go with the redirection */
            wins[i].stale = 1;
        }
    } else {
        xcb_composite_redirect_subwindows(c, root, XCB_COMPOSITE_REDIRECT_MANUAL);
        xcb_map_window(c, overlay);
        for (int i = 0; i < nwins; i++) wins[i].stale = 1;
        changed_all();
    }
    xcb_flush(c);
}

/* ------------------------------------------------------------------------ events --- */
static void handle(xcb_generic_event_t *ev) {
    uint8_t type = ev->response_type & 0x7f;
    if (type == damage_event + XCB_DAMAGE_NOTIFY) {
        xcb_damage_notify_event_t *d = (void *)ev;
        struct win *w = find(d->drawable);
        if (!w) return;
        w->changed = 1; /* what changed is read when the frame copies it (take_damage) */
        dirty = 1;
        return;
    }
    if (shape_event && type == shape_event + XCB_SHAPE_NOTIFY) {
        xcb_shape_notify_event_t *e = (void *)ev;
        struct win *w = e->shape_kind == XCB_SHAPE_SK_BOUNDING ? find(e->affected_window) : NULL;
        if (w) read_shape(w), changed_all();
        return;
    }
    if (type == XCB_MAP_NOTIFY || type == XCB_UNMAP_NOTIFY || type == XCB_CONFIGURE_NOTIFY || type == XCB_DESTROY_NOTIFY ||
        type == XCB_REPARENT_NOTIFY || type == XCB_GRAVITY_NOTIFY) {
        xcb_window_t to = ((xcb_map_notify_event_t *)ev)->event; /* all of these have it in the same place */
        if (to != root) { /* about a window inside a terminal: a picture shown, hidden or moved */
            struct win *w = find_terminal(to);
            if (w) read_holes(w), w->glow_dirty = 1, changed_all();
            return;
        }
    }
    switch (type) {
    case XCB_CREATE_NOTIFY: {
        xcb_create_notify_event_t *e = (void *)ev;
        if (e->parent == root) add_win(e->window, -1);
        break;
    }
    case XCB_DESTROY_NOTIFY: {
        struct win *w = find(((xcb_destroy_notify_event_t *)ev)->window);
        if (!w) break;
        if (w->img.set && w->anim == AN_HIDE) { /* closed: finish as a closing, from our copy */
            w->dead = 1;
            start_anim(w, AN_CLOSE);
            if (!w->anim) remove_at((int)(w - wins), 1);
        } else {
            remove_at((int)(w - wins), 1);
        }
        break;
    }
    case XCB_REPARENT_NOTIFY: {
        xcb_reparent_notify_event_t *e = (void *)ev;
        if (e->parent == root) add_win(e->window, -1);
        else remove_win(e->window, 0);
        break;
    }
    case XCB_MAP_NOTIFY: {
        struct win *w = find(((xcb_map_notify_event_t *)ev)->window);
        if (w && w->ghost) w->mapped = 1;
        else if (w) {
            w->mapped = 1, w->stale = 1;
            w->override = ((xcb_map_notify_event_t *)ev)->override_redirect;
            classify(w), read_shape(w);
            start_anim(w, w->ever_mapped ? AN_SHOW : AN_OPEN);
            w->ever_mapped = 1;
            changed_all();
        }
        break;
    }
    case XCB_UNMAP_NOTIFY: {
        struct win *w = find(((xcb_unmap_notify_event_t *)ev)->window);
        if (w) {
            w->mapped = 0;
            if (w->img.set) start_anim(w, AN_HIDE); /* fades out from the last picture of it */
            if (w->anim != AN_HIDE) drop_image(w);
            changed_all();
        }
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *e = (void *)ev;
        if (e->window == root) { /* the screen changed size */
            sw = e->width, sh = e->height;
            vkDeviceWaitIdle(dev);
            create_swapchain();
            make_levels();
            changed_all();
            break;
        }
        struct win *w = find(e->window);
        if (!w) break;
        int moved = w->x != e->x || w->y != e->y, resized = w->w != e->width || w->h != e->height || w->bw != e->border_width;
        if (resized && !w->ghost) w->stale = 1;
        if ((moved || resized) && w->mapped && w->img.set && w->anim != AN_OPEN) start_anim(w, AN_MOVE); /* from where it is */
        w->x = e->x, w->y = e->y, w->w = e->width, w->h = e->height, w->bw = e->border_width;
        w->override = e->override_redirect;
        if (resized && !w->ghost) read_shape(w);
        restack(e->window, e->above_sibling);
        changed_all();
        break;
    }
    case XCB_CIRCULATE_NOTIFY: {
        xcb_circulate_notify_event_t *e = (void *)ev;
        if (e->place == XCB_PLACE_ON_TOP) restack(e->window, nwins ? wins[nwins - 1].id : 0);
        else restack(e->window, 0);
        changed_all();
        break;
    }
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *e = (void *)ev;
        if (e->window == root && e->atom == atoms[A_ACTIVE]) active = prop32(root, atoms[A_ACTIVE]), changed_all();
        else if (e->window == root && (e->atom == atoms[A_ROOTPMAP] || e->atom == atoms[A_ESETROOT])) load_wallpaper();
        else if (e->window == root && e->atom == atoms[A_EINK]) eink_switch(prop32(root, atoms[A_EINK]) != 0);
        else if (e->atom == atoms[A_TYPE] || e->atom == XCB_ATOM_WM_CLASS || e->atom == atoms[A_WM_STATE]) {
            struct win *w = find(e->window);
            if (w && w->mapped && !w->ghost) classify(w), changed_all();
        }
        break;
    }
    }
}

static volatile sig_atomic_t quit, reload, refresh;
static void on_signal(int s) {
    if (s == SIGUSR1) reload = 1; /* as cbar: re-read the colour file */
    else if (s == SIGUSR2) refresh = 1; /* e-ink: a full refresh */
    else quit = 1;
}

static void list_windows(void) {
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, xcb_query_tree(c, root), NULL);
    xcb_window_t *kids = xcb_query_tree_children(t);
    for (int i = 0; i < xcb_query_tree_children_length(t); i++) add_win(kids[i], -1);
    free(t);
    const char *kinds[] = {"normal", "popup", "flat", "noshadow"};
    struct win *top = top_window();
    for (int i = nwins - 1; i >= 0; i--) {
        struct win *w = &wins[i];
        if (!w->mapped || w->ghost) continue;
        printf("0x%08x %-8s depth %2d %4dx%-4d at %5d,%-5d%s%s\n", w->id, kinds[w->kind], w->depth, w->w, w->h, w->x,
               w->y, fullscreen(w) ? " fullscreen" : "", w->override ? " override" : "");
        if (w == top)
            printf("  -> top ordinary window: %s\n", w->depth != 32 && fullscreen(w) ? "would be shown directly"
                                                                                    : "would be composited");
    }
}

int main(int argc, char **argv) {
    double t_start = now();
    /* first: cwal's reload sends SIGUSR1, whose default action would end ccomp while it starts up */
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_signal);
    signal(SIGUSR2, on_signal);
    c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) die("cannot open the display");
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    root = scr->root, sw = scr->width_in_pixels, sh = scr->height_in_pixels;
    for (int i = 0; i < A_COUNT; i++) atoms[i] = intern(atom_names[i]);
    if (argc > 1 && !strcmp(argv[1], "-e")) { /* the running ccomp sees the property change */
        uint32_t on = argc > 2 ? atoi(argv[2]) != 0 : !prop32(root, atoms[A_EINK]);
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, root, atoms[A_EINK], XCB_ATOM_CARDINAL, 32, 1, &on);
        xcb_flush(c);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "-l")) {
        free(xcb_damage_query_version_reply(c, xcb_damage_query_version(c, 1, 1), NULL));
        list_windows();
        return 0;
    }

    /* only one compositor at a time: the owner of _NET_WM_CM_S0 */
    xcb_atom_t cm = intern("_NET_WM_CM_S0");
    xcb_get_selection_owner_reply_t *own = xcb_get_selection_owner_reply(c, xcb_get_selection_owner(c, cm), NULL);
    if (own && own->owner) die("another compositor is running");
    free(own);
    xcb_window_t me = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, me, root, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
                      XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_set_selection_owner(c, me, cm, XCB_CURRENT_TIME);

    xcb_composite_query_version_reply_t *cv = xcb_composite_query_version_reply(c, xcb_composite_query_version(c, 0, 4), NULL);
    xcb_damage_query_version_reply_t *dv = xcb_damage_query_version_reply(c, xcb_damage_query_version(c, 1, 1), NULL);
    xcb_xfixes_query_version_reply_t *fv = xcb_xfixes_query_version_reply(c, xcb_xfixes_query_version(c, 5, 0), NULL);
    xcb_dri3_query_version_reply_t *d3 = xcb_dri3_query_version_reply(c, xcb_dri3_query_version(c, 1, 0), NULL);
    if (!cv || !dv || !fv || !d3 || d3->major_version < 1)
        die("the X server needs Composite, Damage, XFixes and DRI3");
    free(cv), free(dv), free(fv), free(d3);
    xcb_sync_initialize_reply_t *sv = xcb_sync_initialize_reply(c, xcb_sync_initialize(c, 3, 1), NULL);
    if (sv && (sv->major_version > 3 || (sv->major_version == 3 && sv->minor_version >= 1))) {
        copy_fence = xcb_generate_id(c);
        xcb_sync_create_fence(c, root, copy_fence, 0);
    } else {
        fprintf(stderr, "ccomp: no SYNC fences: a changed box may now and then show what it was before\n");
    }
    free(sv);
    damage_event = xcb_get_extension_data(c, &xcb_damage_id)->first_event;
    const xcb_query_extension_reply_t *se = xcb_get_extension_data(c, &xcb_shape_id);
    if (se && se->present) shape_event = se->first_event;

    /* draw on the overlay window, which takes no input: clicks go through to the windows */
    xcb_composite_get_overlay_window_reply_t *ov = xcb_composite_get_overlay_window_reply(c, xcb_composite_get_overlay_window(c, root), NULL);
    if (!ov) die("no overlay window");
    overlay = ov->overlay_win;
    free(ov);
    xcb_xfixes_region_t empty = xcb_generate_id(c);
    xcb_xfixes_create_region(c, empty, 0, NULL);
    xcb_xfixes_set_window_shape_region(c, overlay, XCB_SHAPE_SK_INPUT, 0, 0, empty);
    xcb_xfixes_destroy_region(c, empty);

    xcb_grab_server(c); /* nothing changes while the windows are taken over */
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(c, root, XCB_CW_EVENT_MASK, &mask);
    xcb_composite_redirect_subwindows(c, root, XCB_COMPOSITE_REDIRECT_MANUAL);
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, xcb_query_tree(c, root), NULL);
    if (t) {
        xcb_window_t *kids = xcb_query_tree_children(t);
        for (int i = 0; i < xcb_query_tree_children_length(t); i++) add_win(kids[i], -1); /* bottom to top */
        free(t);
    }
    xcb_ungrab_server(c);
    active = prop32(root, atoms[A_ACTIVE]);
    xcb_flush(c);

    vulkan_init();
    load_wallpaper();
    load_colors();
    eink_switch(prop32(root, atoms[A_EINK]) != 0); /* left on by the last ccomp, or set before it started */

    struct pollfd pfd = {.fd = xcb_get_file_descriptor(c), .events = POLLIN};
    double t_ready = 0;
    while (!quit) {
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(c))) {
            handle(ev);
            free(ev);
        }
        if (xcb_connection_has_error(c)) break;
        if (reload) reload = 0, load_colors(), changed_all();
        if (refresh) refresh = 0, eink_refresh();
        check_fullscreen();
        if ((dirty || eink_settling) && !unredirected) {
            if (dirty) eink_changed = now();
            dirty = 0;
            render(); /* waits for vsync when frames queue up, which paces the loop */
            if (!t_ready) t_ready = now();
            continue;
        }
        if (poll(&pfd, 1, -1) < 0 && errno != EINTR) break;
    }
    vkDeviceWaitIdle(dev);
    empty_trash(frames_drawn);
    if (getenv("CCOMP_DEBUG")) {
        double run = now() - t_ready, cpu = cpu_now();
        fprintf(stderr, "ccomp: first frame %.1f ms after start; %ld frames in %.1f s (%.1f a second); "
                        "%.2f ms of CPU a frame; %.1f%% of one core overall\n",
                (t_ready - t_start) * 1e3, frames_drawn, run, frames_drawn / run, frames_drawn ? render_cpu / frames_drawn * 1e3 : 0,
                100 * cpu / (now() - t_start));
    }
    if (!unredirected) xcb_composite_unredirect_subwindows(c, root, XCB_COMPOSITE_REDIRECT_MANUAL);
    xcb_composite_release_overlay_window(c, root);
    xcb_flush(c);
    return 0;
}
