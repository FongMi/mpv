// Inject initialization failures into the production VO with tracked GPU owners.
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define HAVE_ANDROID 1
enum stage { SUCCESS, RA, GPU, SWAPCHAIN, OVERLAY, SURFACE, RENDERER };
static enum stage fail_at;
static int attempts;
static bool fail_both;
static const char *first_dovi_context = "androidvk";
#define MP_WARN(...) ((void)0)
static int ra, swapchain, overlay, renderer;
static bool owns_ra, owns_gpu, owns_overlay;
struct m_obj_settings { const char *name; };
static struct ra_ctx_opts {
    bool want_alpha;
    struct m_obj_settings *context_list, *context_type_list;
} opts;
static struct gpu_ctx { void *swapchain; } gpu = {&swapchain};
struct priv {
    void *ra_ctx, *log, *sw, *osd_overlay, *renderer, *stats;
    struct gpu_ctx *context;
};
struct vo {
    struct priv *priv;
    void *log, *hwdec_devs;
    struct {
        bool android_dovi_fel, android_dovi_p5, android_dovi_gles;
        bool android_dovi_vulkan_probe;
    } extra;
};

#define mp_get_config_group(...) (&opts)
#define mppl_video_opts_want_alpha(...) false
#define talloc_free(ptr) ((void)(ptr))
#define gpu_ctx_create(...) ((owns_gpu = fail_at != GPU) ? &gpu : NULL)
#define gpu_ctx_create_swapchain(...) (fail_at != SWAPCHAIN)
#define android_osd_overlay_create(...) ((owns_overlay = fail_at != OVERLAY) ? &overlay : NULL)
#define android_osd_overlay_set_surface(...) (fail_at != SURFACE)
#define mppl_video_init(...) (fail_at == RENDERER ? NULL : &renderer)
#define mppl_video_stats(ptr) (ptr)
#define publish_motion_info(...) ((void)0)
#define mppl_video_set_osd_source(...) ((void)0)
#define mppl_video_configure_queue(...) ((void)0)
#define hwdec_devices_create() (&renderer)
#define hwdec_devices_set_loader(...) ((void)0)
#define mppl_video_init_hwdecs(...) ((void)0)

static void *ra_ctx_create(struct vo *vo, struct ra_ctx_opts options)
{
    assert(!owns_ra && !owns_gpu && !owns_overlay);
    attempts++;
    if (vo->extra.android_dovi_fel ||
        (vo->extra.android_dovi_p5 && options.context_list)) {
        assert(options.context_list && !options.context_type_list);
        assert(!options.context_list[1].name);
        const char *context = attempts == 1 && !vo->extra.android_dovi_gles
                              ? first_dovi_context : "android";
        assert(!strcmp(options.context_list[0].name, context));
        if (attempts == 2 && !fail_both)
            fail_at = SUCCESS;
    } else {
        assert(options.context_list == opts.context_list);
        assert(options.context_type_list == opts.context_type_list);
    }
    owns_ra = fail_at != RA;
    return owns_ra ? &ra : NULL;
}

static void android_osd_overlay_destroy(void *ptr)
{
    if (ptr) {
        assert(ptr == &overlay && owns_overlay && owns_gpu && owns_ra);
        owns_overlay = false;
    }
}

static void gpu_ctx_destroy(struct gpu_ctx **ptr)
{
    if (*ptr) {
        assert(*ptr == &gpu && !owns_overlay && owns_gpu && owns_ra);
        owns_gpu = false;
        *ptr = NULL;
    }
}

static void ra_ctx_destroy(void **ptr)
{
    if (*ptr) {
        assert(*ptr == &ra && !owns_overlay && !owns_gpu && owns_ra);
        owns_ra = false;
        *ptr = NULL;
    }
}

#include "vo_gpu_next_preinit.h"

static void test_preinit(bool fel)
{
    static struct m_obj_settings automatic[] = {{.name = "auto"}, {0}};
    static struct m_obj_settings opengl[] = {{.name = "opengl"}, {0}};
    struct m_obj_settings *configured = fel ? automatic : opengl;
    opts.context_type_list = configured;
    fail_both = true;
    for (fail_at = RA; fail_at <= RENDERER; fail_at++) {
        attempts = 0;
        struct priv p = {0};
        struct vo vo = {.priv = &p, .extra.android_dovi_fel = fel};
        assert(preinit(&vo) < 0);
        assert(attempts == (fel ? 2 : 1));
        assert(!p.ra_ctx && !p.context && !p.sw && !p.osd_overlay);
        assert(!owns_ra && !owns_gpu && !owns_overlay && !vo.hwdec_devs);
    }
    attempts = 0;
    fail_at = SUCCESS;
    struct priv p = {0};
    struct vo vo = {.priv = &p, .extra.android_dovi_fel = fel};
    assert(preinit(&vo) == 0 && attempts == 1);
    assert(!opts.context_list && opts.context_type_list == configured);
    assert(owns_ra && owns_gpu && owns_overlay);
    assert(p.sw == &swapchain && p.renderer == &renderer && vo.hwdec_devs);
    android_osd_overlay_destroy(p.osd_overlay);
    gpu_ctx_destroy(&p.context);
    ra_ctx_destroy(&p.ra_ctx);
}

static void test_dovi_vulkan(bool fel, bool probe)
{
    static struct m_obj_settings vk[] = {{.name = "vulkan"}, {0}};
    fail_both = false;
    for (enum stage stage = SUCCESS; stage <= RENDERER; stage++) {
        fail_at = stage;
        attempts = 0;
        opts.context_type_list = vk;
        struct priv p = {0};
        struct vo vo = {
            .priv = &p, .extra.android_dovi_p5 = !fel,
            .extra.android_dovi_fel = fel,
            .extra.android_dovi_vulkan_probe = probe,
        };
        bool fallback = stage != SUCCESS && !probe;
        assert((preinit(&vo) == 0) == (stage == SUCCESS || fallback));
        assert(attempts == (fallback ? 2 : 1));
        assert(vo.extra.android_dovi_gles == fallback);
        assert(!opts.context_list && opts.context_type_list == vk);
        if (stage == SUCCESS || fallback) {
            assert(owns_ra && owns_gpu && owns_overlay && vo.hwdec_devs);
            android_osd_overlay_destroy(p.osd_overlay);
            gpu_ctx_destroy(&p.context);
            ra_ctx_destroy(&p.ra_ctx);
        } else {
            assert(!p.ra_ctx && !p.context && !p.sw && !p.osd_overlay);
            assert(!vo.hwdec_devs);
        }
        assert(!owns_ra && !owns_gpu && !owns_overlay);
    }
}

static void test_profile5_failure(void)
{
    static struct m_obj_settings vk[] = {{.name = "vulkan"}, {0}};
    static struct m_obj_settings gl[] = {{.name = "opengl"}, {0}};
    opts.context_type_list = vk;
    struct priv p = {0};
    struct vo vo = {.priv = &p, .extra.android_dovi_p5 = true};
    fail_at = SWAPCHAIN;
    fail_both = true;
    attempts = 0;
    assert(preinit(&vo) < 0 && attempts == 2);
    assert(!owns_ra && !owns_gpu && !owns_overlay);
    opts.context_type_list = gl;
    attempts = 0;
    assert(preinit(&vo) < 0 && attempts == 1);

    opts.context_type_list = vk;
    vo.extra.android_dovi_gles = true;
    attempts = 0;
    assert(preinit(&vo) < 0 && attempts == 1);
    vo.extra.android_dovi_p5 = false;
    vo.extra.android_dovi_fel = true;
    attempts = 0;
    assert(preinit(&vo) < 0 && attempts == 1);
}

static void test_fel_gles(void)
{
    static struct m_obj_settings android[] = {{.name = "android"}, {0}};
    static struct m_obj_settings auto_ctx[] = {{.name = "auto"}, {0}};
    static struct m_obj_settings opengl[] = {{.name = "opengl"}, {0}};
    const struct ra_ctx_opts selections[] = {
        {.context_list = android, .context_type_list = opengl},
        {.context_list = android},
        {.context_list = auto_ctx, .context_type_list = opengl},
        {.context_type_list = opengl},
    };

    first_dovi_context = "android";
    fail_both = true;
    for (size_t i = 0; i < sizeof(selections) / sizeof(selections[0]); i++) {
        opts = selections[i];
        for (enum stage stage = SUCCESS; stage <= RENDERER; stage++) {
            fail_at = stage;
            attempts = 0;
            struct priv p = {0};
            struct vo vo = {.priv = &p, .extra.android_dovi_fel = true};
            assert((preinit(&vo) == 0) == (stage == SUCCESS));
            assert(attempts == 1);
            assert(vo.extra.android_dovi_fel && !vo.extra.android_dovi_gles);
            assert(opts.context_list == selections[i].context_list);
            assert(opts.context_type_list == selections[i].context_type_list);
            if (stage == SUCCESS) {
                assert(owns_ra && owns_gpu && owns_overlay && vo.hwdec_devs);
                android_osd_overlay_destroy(p.osd_overlay);
                gpu_ctx_destroy(&p.context);
                ra_ctx_destroy(&p.ra_ctx);
            } else {
                assert(!p.ra_ctx && !p.context && !p.sw && !p.osd_overlay);
                assert(!owns_ra && !owns_gpu && !owns_overlay && !vo.hwdec_devs);
            }
        }
    }
    first_dovi_context = "androidvk";
    opts = (struct ra_ctx_opts){0};
}

int main(void)
{
    test_fel_gles();
    test_dovi_vulkan(false, false);
    test_dovi_vulkan(true, false);
    test_dovi_vulkan(false, true);
    test_dovi_vulkan(true, true);
    test_profile5_failure();
    test_preinit(false);
    test_preinit(true);
    return 0;
}
