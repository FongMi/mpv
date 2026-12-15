// SPDX-License-Identifier: LGPL-2.1-or-later
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define mp_assert assert
#define MP_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define mp_err(...) ((void)0)
#define mp_verbose(...) ((void)0)
typedef uint32_t VkFormatFeatureFlags;
typedef int VkSemaphore;
typedef int AImage;
typedef int VkResult;
typedef struct { VkSemaphore sem; uint64_t value; } pl_vulkan_sem;
typedef struct { int sType, semaphore, handleType; } VkSemaphoreGetFdInfoKHR;
enum {
    VK_SUCCESS = 0, VK_NULL_HANDLE = 0,
    VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_FOREIGN_EXT,
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT = 1,
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT = 2,
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT = 4,
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_SEPARATE_RECONSTRUCTION_FILTER_BIT = 8,
};
enum {
    VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
    VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
    VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
    VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
    VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
    PL_COLOR_SYSTEM_BT_601, PL_COLOR_SYSTEM_BT_709, PL_COLOR_SYSTEM_BT_2020_NC,
    PL_COLOR_LEVELS_LIMITED, PL_COLOR_LEVELS_FULL,
};
typedef struct {
    int suggestedYcbcrModel, suggestedYcbcrRange;
} VkAndroidHardwareBufferFormatPropertiesANDROID;
struct pl_color_repr { int sys, levels; };

#include "aimage_vulkan_types.h"

struct buffer { int refs; void *opaque; };
struct mp_image { struct buffer *bufs[1]; void *planes[4]; };
#define av_buffer_get_ref_count(b) ((b)->refs)
#define av_buffer_get_opaque(b) ((b)->opaque)
#define mp_image_unrefp(s) (*(s) = NULL)
struct vk_input {
    int users, release_fence;
    bool removed, buffer, release_pending;
    void *ratex;
    int pltex, acquire_pending, last_used;
};
#define INPUT_CACHE_SIZE FRAME_COUNT
struct ra_hwdec_mapper { struct ra_hwdec_surface *surface; void *tex[4]; };
struct cached_acquire { int release_fence; VkSemaphore semaphore; };
struct aimagereader_vk_direct {
    struct ra_hwdec_mapper *mapper;
    int frame_index, num_inputs, num_acquire_cache;
    struct vk_frame frames[FRAME_COUNT];
    struct vk_input inputs[FRAME_COUNT];
    struct cached_acquire acquire_cache[2];
    int acquire_cache_stalls, acquire_sem_cached;
    bool gpu;
    int device;
    void (*DestroySemaphore)(int, VkSemaphore, void *);
    VkResult (*GetSemaphoreFd)(int, const VkSemaphoreGetFdInfoKHR *, int *);
    bool release_sync_fd;
    int early_releases, gpu_finishes;
    struct {
        void (*AImage_delete)(AImage *);
        void (*AImage_deleteAsync)(AImage *, int);
    } api;
};

struct hold_params {
    int tex, layout, qf;
    pl_vulkan_sem semaphore;
};
#define pl_vulkan_hold_params(...) (&(struct hold_params){__VA_ARGS__})
static pl_vulkan_sem signal;
static int returned, destroyed, exported_fd, async_returns;
static bool fail_hold, fail_export, fail_dup, fail_wait;
static int closed_fds, destroyed_acquires;
#define close(fd) do { assert((fd) >= 0); closed_fds++; } while (0)

static bool pl_vulkan_hold_ex(bool gpu, const struct hold_params *params)
{
    assert(gpu && params->qf == VK_QUEUE_FAMILY_FOREIGN_EXT);
    signal = params->semaphore;
    return !fail_hold;
}
static int get_fd(int device, const VkSemaphoreGetFdInfoKHR *info, int *fd)
{
    assert(info->semaphore == signal.sem && !signal.value);
    *fd = exported_fd;
    return fail_export ? -1 : VK_SUCCESS;
}
static int mp_dup_cloexec(int fd)
{
    assert(fd >= 0 && fd == exported_fd);
    return fail_dup ? -1 : fd + 1;
}
static bool release_fence_signaled(int fd)
{
    return fd == 11;
}
static bool init_release_semaphore(struct aimagereader_vk_direct *p,
                                   struct vk_frame *frame)
{
    assert(!p->release_sync_fd);
    frame->release = (pl_vulkan_sem){.sem = 8, .value = 1};
    return true;
}
static bool wait_release(struct aimagereader_vk_direct *p, pl_vulkan_sem release)
{
    assert(signal.sem == release.sem && signal.value == release.value);
    return !fail_wait;
}
static void mark_acquire_cache_ready(struct aimagereader_vk_direct *p);
static void finish_gpu(struct aimagereader_vk_direct *p, const char *reason)
{
    assert(p->gpu && reason);
    p->gpu_finishes++;
    mark_acquire_cache_ready(p);
}
static void delete_image(AImage *image)
{
    assert(image);
    returned++;
}
static void delete_async(AImage *image, int fd)
{
    assert(image && fd >= 0 && fd == exported_fd);
    async_returns++;
}
static void destroy_semaphore(int device, VkSemaphore sem, void *allocator)
{
    assert(sem && !allocator);
}
static void destroy_input(struct aimagereader_vk_direct *p, struct vk_input *input)
{
    assert(!input->users);
    *input = (struct vk_input){0};
}
static void talloc_free(struct aimagereader_vk_direct *p)
{
    assert(!p->num_inputs);
    destroyed++;
}
static void destroy_acquire_semaphore(struct aimagereader_vk_direct *p,
                                      VkSemaphore *sem)
{
    if (*sem)
        destroyed_acquires++;
    *sem = 0;
}
void aimagereader_vk_direct_destroy(struct aimagereader_vk_direct **state);
int aimagereader_vk_direct_reuse(struct aimagereader_vk_direct *p,
                                struct mp_image *frame);
#include "aimage_vulkan_functions.h"

static void test_surface_lifetime(void)
{
    returned = 0;
    struct ra_hwdec_mapper mapper = {0};
    struct aimagereader_vk_direct state = {
        .mapper = &mapper, .gpu = true, .frame_index = -1, .num_inputs = FRAME_COUNT,
        .DestroySemaphore = destroy_semaphore, .api.AImage_delete = delete_image,
    };
    AImage images[FRAME_COUNT];
    struct aimagereader_vk_direct *p = &state;
    for (int i = 0; i < FRAME_COUNT; i++) {
        struct vk_frame *frame = next_frame(p);
        assert(frame == &state.frames[i]);
        frame->source_image = &images[i];
        frame->release = (pl_vulkan_sem){.sem = i + 1, .value = 1};
        frame->input = &p->inputs[i];
        *frame->input = (struct vk_input){.users = 1, .buffer = true, .ratex = frame};
        expose_input(p, frame);
        assert(mapper.tex[0] == frame && mapper.surface == &frame->surface);
        mapper.surface->retained = true;
    }
    assert(!next_frame(p));
    mapper.surface->release(mapper.surface);
    assert(next_frame(p) == &state.frames[2]);
    assert(retire_imports(p)); // sampler change with two queued surfaces
    assert(returned == 1 && !p->inputs[2].buffer);
    assert(p->inputs[0].removed && p->inputs[1].removed);
    aimagereader_vk_direct_destroy(&p);
    assert(!p && !destroyed && returned == 1 && !state.gpu_finishes);
    struct ra_hwdec_surface *a = &state.frames[0].surface;
    struct ra_hwdec_surface *b = &state.frames[1].surface;
    b->release(b);
    assert(!destroyed && returned == 2 && state.inputs[0].buffer);
    assert(!state.gpu_finishes);
    a->release(a);
    assert(destroyed == 1 && returned == 3);
}

static void test_failed_reconfiguration(void)
{
    struct aimagereader_vk_direct p = {
        .gpu = true, .num_inputs = 2, .api.AImage_delete = delete_image,
    };
    AImage images[2];
    for (int i = 0; i < 2; i++) {
        p.inputs[i] = (struct vk_input){.users = 1, .buffer = true};
        p.frames[i] = (struct vk_frame){
            .source_image = &images[i], .input = &p.inputs[i],
            .release = {i + 1, 1},
        };
    }
    returned = 0;
    fail_wait = true;
    assert(!retire_imports(&p));
    fail_wait = false;
    assert(returned == 2 && !p.num_inputs);
    assert(retire_imports(&p) && returned == 2);
}

static void test_release_sync(void)
{
    struct aimagereader_vk_direct p = {
        .gpu = true, .release_sync_fd = true, .GetSemaphoreFd = get_fd,
        .DestroySemaphore = destroy_semaphore,
        .api = {delete_image, delete_async},
    };
    struct vk_input input = {.users = 1};
    AImage image;
    struct vk_frame frame = {
        .release.sem = 7, .source_image = &image, .input = &input,
        .acquire = 3, .acquire_in_use = true,
    };
    returned = 0;
    exported_fd = 10;
    assert(finish_frame(&p, &frame) && async_returns == 1 && !returned);
    assert(!frame.acquire && !frame.input && !frame.source_image);
    assert(!input.users && input.release_pending && input.release_fence == 11);
    assert(input.acquire_pending == 3 && !p.gpu_finishes);

    // Successful export of a completed signal needs no fd, wait or reset.
    exported_fd = -1;
    input = (struct vk_input){.users = 1};
    frame.source_image = &image;
    frame.input = &input;
    assert(finish_frame(&p, &frame) && returned == 1 && !p.gpu_finishes);
    assert(frame.release.sem == 7 && !frame.release.value && p.release_sync_fd);
    assert(finish_frame(&p, &frame) && returned == 1);

    exported_fd = 10;
    fail_dup = true;
    input.users = 1;
    frame.source_image = &image;
    frame.input = &input;
    assert(finish_frame(&p, &frame) && async_returns == 2 && p.gpu_finishes == 1);
    assert(!input.release_pending && p.release_sync_fd);
    fail_dup = false;
    fail_export = true;
    input.users = 1;
    frame.source_image = &image;
    frame.input = &input;
    assert(finish_frame(&p, &frame) && returned == 2 && p.gpu_finishes == 2);
    assert(!p.release_sync_fd && frame.release.value == 1);
    fail_export = false;

    for (int i = 1; i <= 3; i++) {
        input.users = 1;
        frame.source_image = &image;
        frame.input = &input;
        fail_wait = i == 3;
        assert(finish_frame(&p, &frame) == !fail_wait);
        assert(signal.value == (uint64_t)i && !input.users);
        assert(returned == 2 + i && p.gpu_finishes == 2 + fail_wait);
    }
    fail_wait = false;
}

static void test_early_release(void)
{
    struct ra_hwdec_mapper mapper = {0};
    struct aimagereader_vk_direct p = {
        .gpu = true, .mapper = &mapper, .num_inputs = FRAME_COUNT,
        .GetSemaphoreFd = get_fd,
        .api.AImage_delete = delete_image,
    };
    AImage images[FRAME_COUNT];
    struct buffer buffers[FRAME_COUNT];
    struct mp_image sources[FRAME_COUNT], next = {0};
    for (int i = 0; i < FRAME_COUNT; i++) {
        buffers[i] = (struct buffer){.refs = 1, .opaque = &images[i]};
        sources[i] = (struct mp_image){.bufs[0] = &buffers[i], .planes[3] = &images[i]};
        p.inputs[i] = (struct vk_input){.users = 1, .buffer = true};
        p.frames[i] = (struct vk_frame){
            .source_frame = &sources[i], .source_image = &images[i],
            .input = &p.inputs[i], .release.sem = i + 1,
        };
    }
    buffers[1].refs = 2;
    p.frames[2].surface.retained = true;
    assert(aimagereader_vk_direct_reuse(&p, &sources[0]) == 1);
    assert(!p.early_releases && mapper.surface == &p.frames[0].surface);
    assert(aimagereader_vk_direct_reuse(&p, &next) == 0 && !p.early_releases);
    p.release_sync_fd = true;
    exported_fd = -1;
    assert(aimagereader_vk_direct_reuse(&p, &next) == 0);
    assert(p.early_releases == 1 && !p.frames[0].source_frame);
    assert(p.inputs[1].users && p.inputs[2].users);
    assert(next_frame(&p) == &p.frames[0]); // prefer empty over redrawable
    assert(aimagereader_vk_direct_reuse(&p, &sources[1]) == 1);
    buffers[1].refs = 1;
    buffers[1].opaque = NULL;
    assert(aimagereader_vk_direct_reuse(&p, &next) == 0 && p.inputs[1].users);
    buffers[1].opaque = &images[1];
    fail_hold = true;
    assert(aimagereader_vk_direct_reuse(&p, &next) == -1);
    assert(!p.inputs[1].buffer && p.inputs[2].users && p.gpu_finishes == 1);
    fail_hold = false;
}

static void test_input_retirement(void)
{
    struct aimagereader_vk_direct p = {.num_inputs = INPUT_CACHE_SIZE};
    p.inputs[0] = (struct vk_input){.buffer = true, .removed = true,
        .release_pending = true, .release_fence = 9};
    p.inputs[1] = (struct vk_input){.buffer = true, .users = 1};
    p.inputs[2] = (struct vk_input){.buffer = true, .last_used = 2};
    purge_removed_inputs(&p);
    assert(p.inputs[0].buffer && select_input_slot(&p) == &p.inputs[2]);
    p.inputs[0].release_fence = 11;
    purge_removed_inputs(&p);
    assert(!p.inputs[0].buffer && p.inputs[1].users);
}

static void test_acquire_cache(void)
{
    struct aimagereader_vk_direct p = {.gpu = true};
    int fences[] = {4, 5, 11, 6};
    for (int i = 0; i < 4; i++) {
        VkSemaphore sem = i + 1;
        cache_acquire_semaphore(&p, &sem, &fences[i]);
        assert(!sem && fences[i] == -1);
        assert(p.gpu_finishes == (i == 3));
    }
    // The third pair was already signaled, so it could be freed immediately.
    assert(p.acquire_cache_stalls == 1 && p.num_acquire_cache == 2);
    assert(destroyed_acquires == 2 && closed_fds == 3);
    assert(remove_ready_acquire(&p) == 2);
    assert(!remove_ready_acquire(&p));
    mark_acquire_cache_ready(&p);
    assert(remove_ready_acquire(&p) == 4 && closed_fds == 4);
}

int main(void)
{
    for (unsigned f = 0; f < 16; f++) {
        bool filters = f & 8;
#ifdef PL_HAVE_VULKAN_YCBCR_COUPLED_FILTERS
        filters |= !!(f & 4);
#endif
        assert(supports_direct_sampling(f) == ((f & 3) == 3 && filters));
    }
    struct pl_color_repr repr = {PL_COLOR_SYSTEM_BT_709, PL_COLOR_LEVELS_LIMITED};
    VkAndroidHardwareBufferFormatPropertiesANDROID props = {
        VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709, VK_SAMPLER_YCBCR_RANGE_ITU_NARROW,
    };
    assert(matches_yuv_repr(&repr, &props));
    repr.levels = PL_COLOR_LEVELS_FULL;
    assert(!matches_yuv_repr(&repr, &props));
    props.suggestedYcbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    assert(matches_yuv_repr(&repr, &props));
    props.suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020;
    assert(!matches_yuv_repr(&repr, &props));
    repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
    assert(matches_yuv_repr(&repr, &props));
    repr.sys = PL_COLOR_SYSTEM_BT_601;
    props.suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
    assert(matches_yuv_repr(&repr, &props));
    props.suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
    assert(!matches_yuv_repr(&repr, &props));
    test_failed_reconfiguration();
    test_surface_lifetime();
    test_release_sync();
    test_early_release();
    test_input_retirement();
    test_acquire_cache();
}
