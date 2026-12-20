// Actual core/VO lifecycle functions with stubbed codec and dispatch services.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "vo_decoder_flush_types.h"
#ifdef _WIN32
#include <windows.h>
typedef SRWLOCK mp_mutex;
typedef CONDITION_VARIABLE condition;
#define mp_mutex_lock AcquireSRWLockExclusive
#define mp_mutex_unlock ReleaseSRWLockExclusive
#else
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t mp_mutex;
typedef pthread_cond_t condition;
#define mp_mutex_lock pthread_mutex_lock
#define mp_mutex_unlock pthread_mutex_unlock
#endif

#define MP_NOPTS_VALUE (-1e20)
#define talloc_free free
#define TA_FREEP(p) do { free(*(p)); *(p) = NULL; } while (0)

struct vo_frame { int num_vsyncs; bool display_synced; };
struct vo_internal {
    struct timed_lateness late;
    int64_t flips, presentation_delay, last_due;
    mp_mutex lock;
    void *dispatch;
    bool hasframe, hasframe_rendered, send_reset;
    int drop_count, delayed_count, current_frame_id;
    int queued_events, core_wakeups;
    struct vo_frame *current_frame, *frame_queued;
};
struct vo;
struct vo_driver { int (*control)(struct vo *, int, void *); };
struct vo { struct vo_internal *in; const struct vo_driver *driver; };
struct seek_params { int unused; };
struct track { void *dec, *d_sub; };
struct vo_chain { struct vo *vo; };
enum { MPV_EVENT_VIDEO_RECONFIG, STATUS_EOF };
struct MPContext {
    void *filter_root, *demuxer, *encode_lavc_ctx;
    struct track **tracks;
    struct vo *video_out;
    struct vo_chain *vo_chain;
    int video_status, pending_video_frames;
    int num_tracks, play_dir, step_frames, cache_buffer;
    bool paused_for_cache, hrseek_active, hrseek_lastframe, hrseek_backstep;
    bool ab_loop_clip, restart_complete;
    double playback_pts, cache_update_pts;
    struct seek_params current_seek;
};
static struct {
    mp_mutex lock;
    condition wake;
    bool entered, resume, mapped, dispatch, done;
    bool map_valid, flush_before_draw;
    int serial, buffer_serial, controls, flushes, control_result;
    void (*fn)(void *);
    void *arg;
} worker;

static void signal_worker(void)
{
#ifdef _WIN32
    WakeAllConditionVariable(&worker.wake);
#else
    pthread_cond_broadcast(&worker.wake);
#endif
}

static void wait_worker(void)
{
#ifdef _WIN32
    assert(SleepConditionVariableSRW(&worker.wake, &worker.lock, 3000, 0));
#else
    struct timespec until;
    assert(clock_gettime(CLOCK_REALTIME, &until) == 0);
    until.tv_sec += 3;
    assert(pthread_cond_timedwait(&worker.wake, &worker.lock, &until) == 0);
#endif
}

#ifdef _WIN32
static DWORD WINAPI render_worker(void *unused)
#else
static void *render_worker(void *unused)
#endif
{
    mp_mutex_lock(&worker.lock);
    worker.entered = true;
    signal_worker();
    while (!worker.resume)
        wait_worker();
    // Mapping the current draw must precede the decoder generation change.
    worker.map_valid = worker.serial == worker.buffer_serial;
    worker.mapped = true;
    signal_worker();
    void (*fn)(void *) = worker.dispatch ? worker.fn : NULL;
    void *arg = worker.arg;
    mp_mutex_unlock(&worker.lock);
    if (fn)
        fn(arg);
    mp_mutex_lock(&worker.lock);
    worker.done = true;
    signal_worker();
    mp_mutex_unlock(&worker.lock);
    return 0;
}

static void mp_dispatch_run(void *queue, void (*fn)(void *), void *arg)
{
    mp_mutex_lock(&worker.lock);
    worker.fn = fn;
    worker.arg = arg;
    worker.dispatch = worker.resume = true;
    signal_worker();
    while (!worker.done)
        wait_worker();
    mp_mutex_unlock(&worker.lock);
}

static void reset_vsync_timings(struct vo *vo) {}
static void wakeup_locked(struct vo *vo) {}
static void vo_seek_reset(struct vo *vo);
static void reset_video_state(struct MPContext *ctx)
{
    if (ctx->video_out)
        vo_seek_reset(ctx->video_out);
    ctx->pending_video_frames = 0;
}
static void mp_filter_reset(void *filter)
{
    struct MPContext *ctx = filter;
    assert(!ctx->pending_video_frames);
    mp_mutex_lock(&worker.lock);
    worker.flushes++;
    worker.flush_before_draw = !worker.mapped;
    worker.serial++;
    worker.resume = true;
    signal_worker();
    while (!worker.done)
        wait_worker();
    mp_mutex_unlock(&worker.lock);
}
static void reset_audio_state(struct MPContext *ctx) {}
static void reset_subtitle_state(struct MPContext *ctx) {}
static void demux_nav_refresh(void *demuxer) {}
static void mp_decoder_wrapper_set_play_dir(void *decoder, int dir) {}
static void sub_set_play_dir(void *sub, int dir) {}
static void update_internal_pause_state(struct MPContext *ctx) {}
static void encode_lavc_discontinuity(void *encoder) {}
static void update_core_idle_state(struct MPContext *ctx) {}
static void mp_notify(struct MPContext *ctx, int event, void *data) {}
static void vo_chain_uninit(struct vo_chain *chain)
{
    assert(worker.controls == 1);
    assert(chain->vo->in->send_reset);
    worker.flushes++;
    worker.serial++;
}

static void wakeup_core(struct vo *vo) { vo->in->core_wakeups++; }

#define AVERROR(x) (-(x))
#define AVERROR_EOF (-999)
#define AVERROR_BUG (-998)
#define AVERROR_EXTERNAL (-997)
#define AV_NOPTS_VALUE INT64_MIN
#define AV_PIX_FMT_MEDIACODEC 1
#define AVDISCARD_ALL 99
#define IMGFMT_CUDA 2
#define IMGFMT_MEDIACODEC 3
#define HWDEC_WAIT_KEYFRAME_COUNT 2
#define MP_DBG(...)
#define MP_ERR(...)
#define mp_assert assert
#define MP_TARRAY_APPEND(ctx, array, num, item) do { (void)(item); abort(); } while (0)

typedef struct codec { int skip_frame, flushes, feeds, reads; } AVCodecContext;
typedef struct frame { void *buf[4]; int64_t pts, pkt_dts, duration; } AVFrame;
typedef struct packet { bool referenced; } AVPacket;
typedef struct bsf { int flushes; } AVBSFContext;
struct mp_image_params { int imgfmt; bool dovi_mapping_required; };
struct mp_image {
    int imgfmt, pts, dts, pkt_duration;
    void *planes[4], *hw_device_ref;
    struct mp_image_params params;
};
enum { HWDEC_ROLE_DEFAULT, HWDEC_ROLE_DOVI_EL };
struct demux_packet { bool keyframe; };
struct hwdec_info { bool copying; int pix_fmt; };
struct hwdec_opts { int software_fallback; };
struct mp_filter { void *priv, *log, *packet_pool; };
typedef struct {
    AVCodecContext *avctx;
    AVFrame *pic;
    AVPacket *avpkt, *hdr10plus_packet;
    AVBSFContext *hdr10plus_bsf;
    struct demux_packet *hdr10plus_input;
    void *codec;
    bool flushing, deferred_eof_reset, hwdec_request_reinit, use_hwdec;
    unsigned int packets_without_output;
    bool hwdec_failed, intra_only, hw_probing, force_eof, hdr10plus_failed;
    bool dovi_mapping_required;
    int hwdec_role;
    void *hwdec_dev;
    int wait_for_keyframe, num_requeue_packets, codec_timebase;
    int num_sent_packets, num_delay_queue, hwdec_fail_count;
    struct hwdec_opts *hwdec_opts;
    struct hwdec_info hwdec;
    struct demux_packet **requeue_packets;
} vd_ffmpeg_ctx;

static bool avcodec_is_open(AVCodecContext *ctx) { return !!ctx; }
static void avcodec_flush_buffers(AVCodecContext *ctx) { ctx->flushes++; }
static int avcodec_send_packet(AVCodecContext *ctx, const void *packet)
{
    ctx->feeds++;
    return 0;
}
static int avcodec_receive_frame(AVCodecContext *ctx, AVFrame *frame)
{
    ctx->reads++;
    return AVERROR_EOF;
}
static void prepare_decoding(struct mp_filter *filter) {}
static void mp_set_av_packet(void *pkt, struct demux_packet *source, int *tbase) {}
static void av_bsf_flush(AVBSFContext *ctx) { ctx->flushes++; }
static void av_packet_unref(AVPacket *pkt) { pkt->referenced = false; }
static int send_hdr10plus_packet(struct mp_filter *vd, AVPacket *input,
                                struct demux_packet *pkt)
{
    abort();
}
static struct demux_packet *demux_copy_packet(void *pool, struct demux_packet *p)
{
    return p;
}
static void send_queued_packet(struct mp_filter *filter) { abort(); }
static void handle_err(struct mp_filter *filter) { abort(); }
static void mp_codec_info_from_av(AVCodecContext *avctx, void *codec) { abort(); }
static struct mp_image *mp_image_from_av_frame(AVFrame *frame) { abort(); }
static void av_frame_unref(AVFrame *frame) { abort(); }
static void *av_buffer_ref(void *buffer) { abort(); }
static double mp_pts_from_av(int64_t value, int *tbase) { return value; }

struct ra_hwdec_mapper_driver { bool consumes_source; };
struct ra_hwdec_mapper { const struct ra_hwdec_mapper_driver *driver; };
struct gl_video {
    struct mp_image_params real_image_params, image_params;
    struct ra_hwdec_mapper *hwdec_mapper;
    int uninit_count, init_count, reset_count;
};

static void uninit_video(struct gl_video *p)
{
    p->uninit_count++;
    p->real_image_params = p->image_params = (struct mp_image_params){0};
}

static void init_video(struct gl_video *p)
{
    assert(p->uninit_count == 1);
    assert(p->image_params.imgfmt == IMGFMT_MEDIACODEC);
    p->init_count++;
}

static void gl_video_reset_surfaces(struct gl_video *p)
{
    assert(p->init_count == 1);
    p->reset_count++;
}

#include "vo_decoder_flush_functions.h"

static void test_gpu_mapper_flush(void)
{
    const struct ra_hwdec_mapper_driver passthrough = {0};
    const struct ra_hwdec_mapper_driver consuming = {.consumes_source = true};
    struct ra_hwdec_mapper mapper = {.driver = &passthrough};
    struct gl_video gpu = {.real_image_params.imgfmt = IMGFMT_MEDIACODEC};
    assert(!gl_video_prepare_decoder_flush(&gpu));
    gpu.hwdec_mapper = &mapper;
    assert(!gl_video_prepare_decoder_flush(&gpu));
    assert(!gpu.uninit_count && !gpu.init_count && !gpu.reset_count);
    mapper.driver = &consuming;
    assert(gl_video_prepare_decoder_flush(&gpu));
    assert(gpu.real_image_params.imgfmt == IMGFMT_MEDIACODEC);
    assert(gpu.uninit_count == 1 && gpu.init_count == 1 && gpu.reset_count == 1);
}

static int retire_decoder_outputs(struct vo *vo, int request, void *data)
{
    assert(request == VOCTRL_PREPARE_DECODER_FLUSH);
    assert(worker.mapped && worker.serial == worker.buffer_serial);
    assert(!vo->in->frame_queued && data == vo->in->current_frame);
    // The backend is called outside the core VO mutex.
    mp_mutex_lock(&vo->in->lock);
    mp_mutex_unlock(&vo->in->lock);
    worker.controls++;
    return worker.control_result;
}

static void test_flush(int result, bool current, bool teardown)
{
    worker.serial = worker.buffer_serial = 1;
    worker.entered = worker.resume = worker.mapped = worker.dispatch = false;
    worker.done = worker.map_valid = worker.flush_before_draw = false;
    worker.controls = worker.flushes = 0;
    worker.control_result = result;
    struct vo_internal in = {0};
    in.flips = 7;
    in.presentation_delay = in.last_due = 1;
    in.late.drop = true;
    in.late.drop_flip = 3;
    in.late.held = 2;
#ifndef _WIN32
    assert(pthread_mutex_init(&in.lock, NULL) == 0);
#endif
    const struct vo_driver driver = {.control = retire_decoder_outputs};
    struct vo vo = {.in = &in, .driver = &driver};
    in.frame_queued = calloc(1, sizeof(*in.frame_queued));
    if (current)
        in.current_frame = calloc(1, sizeof(*in.current_frame));
    struct vo_frame *old = in.current_frame;
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, render_worker, NULL, 0, NULL);
    assert(thread);
#else
    pthread_t thread;
    assert(pthread_create(&thread, NULL, render_worker, NULL) == 0);
#endif
    mp_mutex_lock(&worker.lock);
    while (!worker.entered)
        wait_worker();
    mp_mutex_unlock(&worker.lock);
    struct MPContext ctx = {
        .video_out = &vo,
        .pending_video_frames = !teardown,
    };
    ctx.filter_root = &ctx;
    if (teardown) {
        struct vo_chain chain = {.vo = &vo};
        ctx.vo_chain = &chain;
        uninit_video_chain(&ctx);
        assert(!ctx.vo_chain && ctx.video_status == STATUS_EOF);
    } else {
        reset_playback_state(&ctx);
    }
#ifdef _WIN32
    assert(WaitForSingleObject(thread, 3000) == WAIT_OBJECT_0);
    CloseHandle(thread);
#else
    assert(pthread_join(thread, NULL) == 0);
#endif
    assert(worker.map_valid && !worker.flush_before_draw);
    assert(worker.controls == 1 && worker.flushes == 1);
    assert(!in.frame_queued && in.send_reset);
    assert(in.presentation_delay == INT64_MIN && !in.last_due);
    assert(in.queued_events == VO_EVENT_PRESENTATION_DELAY && in.core_wakeups == 1);
    assert(in.late.prev[0] == INT_MIN && in.late.prev[1] == INT_MIN);
    assert(in.late.judged == 6 && !in.late.drop && !in.late.drop_flip && !in.late.held);
    assert(in.current_frame == (result == VO_TRUE ? NULL : old));
    // A consuming current cannot be selected by a post-reset redraw. Other
    // drivers retain their original redraw frame and reset repeat schedule.
    if (in.current_frame)
        assert(!in.current_frame->num_vsyncs && !in.current_frame->display_synced);
    free(in.current_frame);
#ifndef _WIN32
    pthread_mutex_destroy(&in.lock);
#endif
}

static void test_codec_eof(void)
{
    AVCodecContext codec = {0};
    vd_ffmpeg_ctx ctx = {
        .avctx = &codec, .use_hwdec = true, .hwdec.pix_fmt = AV_PIX_FMT_MEDIACODEC,
        .num_delay_queue = 1,
    };
    struct mp_filter filter = {.priv = &ctx};
    struct demux_packet packet = {.keyframe = true};

    assert(decode_frame(&filter) == AVERROR_EOF);
    assert(!codec.flushes && !ctx.deferred_eof_reset && codec.reads == 1);
    ctx.num_delay_queue = 0;
    assert(decode_frame(&filter) == AVERROR_EOF);
    assert(!codec.flushes && ctx.deferred_eof_reset && codec.reads == 2);
    assert(decode_frame(&filter) == AVERROR_EOF && codec.reads == 2);
    assert(send_packet(&filter, NULL) == AVERROR_EOF && !codec.feeds && !codec.flushes);
    assert(send_packet(&filter, &packet) == 0);
    assert(codec.flushes == 1 && codec.feeds == 1 && !ctx.deferred_eof_reset);
    assert(decode_frame(&filter) == AVERROR_EOF && ctx.deferred_eof_reset);
    reset_avctx(&filter);
    assert(codec.flushes == 2 && !ctx.deferred_eof_reset);
    assert(send_packet(&filter, &packet) == 0 && codec.flushes == 2);

    ctx.hwdec.copying = true;
    assert(decode_frame(&filter) == AVERROR_EOF);
    assert(codec.flushes == 3 && !ctx.deferred_eof_reset);
    ctx.use_hwdec = false;
    assert(decode_frame(&filter) == AVERROR_EOF);
    assert(codec.flushes == 4 && !ctx.deferred_eof_reset);
}

static void test_fel_enhancement_seek_passes_packets_to_decoder(void)
{
    AVCodecContext codec = {0};
    vd_ffmpeg_ctx ctx = {
        .avctx = &codec, .use_hwdec = true, .hwdec_role = HWDEC_ROLE_DOVI_EL,
    };
    struct mp_filter filter = {.priv = &ctx};
    struct demux_packet packet = {0};

    reset_avctx(&filter);
    for (int i = 0; i <= HWDEC_WAIT_KEYFRAME_COUNT; i++)
        assert(send_packet(&filter, &packet) == 0 && codec.feeds == i + 1);
    packet.keyframe = true;
    assert(send_packet(&filter, &packet) == 0 &&
           codec.feeds == HWDEC_WAIT_KEYFRAME_COUNT + 2);
}

static void test_hdr10plus_decoder_reset(void)
{
    AVCodecContext codec = {0};
    AVBSFContext bsf = {0};
    AVPacket output = {.referenced = true};
    struct demux_packet input = {0};
    vd_ffmpeg_ctx ctx = {
        .avctx = &codec, .hdr10plus_bsf = &bsf, .hdr10plus_packet = &output,
        .hdr10plus_input = &input, .hdr10plus_failed = true,
    };
    struct mp_filter filter = {.priv = &ctx};

    assert(decode_frame(&filter) == AVERROR_EOF && !codec.reads);
    reset_avctx(&filter);
    assert(codec.flushes == 1 && bsf.flushes == 1);
    assert(!output.referenced && !ctx.hdr10plus_input);
}

static void test_ordinary_decoder_seek_keeps_keyframe_budget(void)
{
    AVCodecContext codec = {0};
    AVPacket input = {0};
    vd_ffmpeg_ctx ctx = {.avctx = &codec, .avpkt = &input, .use_hwdec = true};
    struct mp_filter filter = {.priv = &ctx};
    struct demux_packet packet = {0};

    reset_avctx(&filter);
    for (int i = 0; i < HWDEC_WAIT_KEYFRAME_COUNT; i++)
        assert(send_packet(&filter, &packet) == 0 && !codec.feeds);
    assert(!ctx.packets_without_output);
    assert(send_packet(&filter, &packet) == 0 && codec.feeds == 1);
    assert(ctx.packets_without_output == 1);
    reset_avctx(&filter);
    assert(!ctx.packets_without_output);
}

int main(void)
{
    test_gpu_mapper_flush();
    test_codec_eof();
    test_fel_enhancement_seek_passes_packets_to_decoder();
    test_hdr10plus_decoder_reset();
    test_ordinary_decoder_seek_keeps_keyframe_budget();
#ifndef _WIN32
    assert(pthread_mutex_init(&worker.lock, NULL) == 0);
    assert(pthread_cond_init(&worker.wake, NULL) == 0);
#endif
    test_flush(VO_TRUE, true, false);
    test_flush(VO_TRUE, false, false);
    test_flush(VO_FALSE, false, false);
    test_flush(VO_FALSE, true, false);
    test_flush(VO_NOTIMPL, true, false);
    test_flush(VO_TRUE, true, true);
#ifndef _WIN32
    pthread_cond_destroy(&worker.wake);
    pthread_mutex_destroy(&worker.lock);
#endif
    puts("decoder flush waits for VO retirement; ordinary redraw is preserved");
    return 0;
}
