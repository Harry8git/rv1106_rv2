#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <rga/im2d.h>
#include <rga/rga.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---------------- Configuration ---------------- */
#define CAM_DEV         "/dev/video11"
#define DMA_HEAP_DEV    "/dev/rk_dma_heap/rk-dma-heap-cma"
#define CAM_W           1920
#define CAM_H           1080
#define CAM_BUFS        3

#define WIDE_W          480
#define WIDE_H          272     // 16-aligned for RGA2 NV12

#define ROI_W           128
#define ROI_H           128

#define UDP_RX_PORT     14602   // Clicks from crsf_mux
#define UDP_TX_PORT     14601   // Target (x,y) to crsf_mux

#define TPL_SIZE        16      // Tight 16x16 core for far targets & fast CPU
#define RAW_PATCH_SIZE  32      // 32x32 buffer for 3-scale probing
#define HIST_LEN        5       // Holds t, t-1, t-2, t-3, t-4 (80 KB in L2)
#define NUM_RAYS        36      // 36-ray Polar Silhouette Contour

#define SYS_HEAP_DEV    "/dev/dma_heap/cma"

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int sig) { (void)sig; g_quit = 1; }

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r < 0 && errno == EINTR);
    return r;
}

/* ---------------- CMA DMA-BUF Allocator + RGA Handle Cache ---------------- */
typedef struct {
    int                 fd;
    size_t              size;
    uint8_t            *map;
    int                 w, h, stride;
    rga_buffer_handle_t rga_h;
} dma_img_t;

static int alloc_cma_nv12(int heap_fd, dma_img_t *img, int w, int h, int stride, size_t min_bytes) {
    memset(img, 0, sizeof(*img));
    img->fd = -1;
    img->w = w; img->h = h; img->stride = stride;
    size_t sz = (size_t)stride * (size_t)h * 3 / 2;
    if (min_bytes > sz) sz = min_bytes;
    sz = (sz + 4095u) & ~4095u;

    struct dma_heap_allocation_data alloc = {
        .len = sz, .fd_flags = O_RDWR | O_CLOEXEC, .heap_flags = 0
    };
    if (xioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc) < 0) return -1;

    uint8_t *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, (int)alloc.fd, 0);
    if (p == MAP_FAILED) {
        close((int)alloc.fd);
        return -1;
    }
    img->fd = (int)alloc.fd;
    img->size = sz;
    img->map = p;

    im_handle_param_t hp = {
        .width = (uint32_t)stride,
        .height = (uint32_t)h,
        .format = RK_FORMAT_YCbCr_420_SP
    };
    img->rga_h = importbuffer_fd(img->fd, &hp);
    return 0;
}

static void free_cma_img(dma_img_t *img) {
    if (img->rga_h) releasebuffer_handle(img->rga_h);
    if (img->map && img->map != MAP_FAILED) munmap(img->map, img->size);
    if (img->fd >= 0) close(img->fd);
    memset(img, 0, sizeof(*img));
    img->fd = -1;
}

static inline rga_buffer_t rga_wrap_img(const dma_img_t *img) {
    if (img->rga_h) {
        return wrapbuffer_handle_t(img->rga_h, img->w, img->h, img->stride, img->h, RK_FORMAT_YCbCr_420_SP);
    }
    return wrapbuffer_fd_t(img->fd, img->w, img->h, img->stride, img->h, RK_FORMAT_YCbCr_420_SP);
}

static inline rga_buffer_t rga_wrap_y400(const dma_img_t *img) {
    if (img->rga_h) {
        return wrapbuffer_handle_t(img->rga_h, img->w, img->h, img->stride, img->h, RK_FORMAT_YCbCr_400);
    }
    return wrapbuffer_fd_t(img->fd, img->w, img->h, img->stride, img->h, RK_FORMAT_YCbCr_400);
}

static void dmabuf_sync_cpu(int fd, bool start) {
    struct dma_buf_sync s = {
        .flags = (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_READ
    };
    xioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

/* ---------------- Camera + RGA Session ---------------- */
typedef struct {
    int       heap_fd;
    int       sys_heap_fd;
    int       v4l2_fd;
    uint32_t  buf_type;
    dma_img_t cam[CAM_BUFS];
    dma_img_t wide[2];
    dma_img_t roi[2];
    int       ping;
    bool      active;
} capture_ctx_t;

static int qbuf_cam(capture_ctx_t *c, uint32_t idx) {
    struct v4l2_buffer b = {0};
    struct v4l2_plane pl = {0};
    b.type = c->buf_type;
    b.memory = V4L2_MEMORY_DMABUF;
    b.index = idx;
    if (c->buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        pl.m.fd = c->cam[idx].fd;
        pl.length = (uint32_t)c->cam[idx].size;
        b.m.planes = &pl;
        b.length = 1;
    } else {
        b.m.fd = c->cam[idx].fd;
        b.length = (uint32_t)c->cam[idx].size;
    }
    return xioctl(c->v4l2_fd, VIDIOC_QBUF, &b);
}

static void stop_capture(capture_ctx_t *c) {
    if (!c->active) return;
    if (c->v4l2_fd >= 0) {
        enum v4l2_buf_type t = c->buf_type;
        xioctl(c->v4l2_fd, VIDIOC_STREAMOFF, &t);
        close(c->v4l2_fd);
        c->v4l2_fd = -1;
    }
    for (int i = 0; i < CAM_BUFS; i++) free_cma_img(&c->cam[i]);
    for (int i = 0; i < 2; i++) {
        free_cma_img(&c->wide[i]);
        free_cma_img(&c->roi[i]);
    }
    if (c->sys_heap_fd >= 0) { close(c->sys_heap_fd); c->sys_heap_fd = -1; }
    if (c->heap_fd >= 0) { close(c->heap_fd); c->heap_fd = -1; }
    c->active = false;
    fprintf(stderr, "[tracker] Paused: /dev/video11 closed, CMA freed (0%% load)\n");
}

static int start_capture(capture_ctx_t *c) {
    if (c->active) return 0;
    c->heap_fd = open(DMA_HEAP_DEV, O_RDWR | O_CLOEXEC);
    if (c->heap_fd < 0) { perror("open dma_heap"); return -1; }

    c->sys_heap_fd = open(SYS_HEAP_DEV, O_RDWR | O_CLOEXEC);
    if (c->sys_heap_fd < 0) {
        perror("open sys_heap (falling back to CMA)");
    }

    c->v4l2_fd = open(CAM_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (c->v4l2_fd < 0) { perror("open video11"); goto fail; }

    struct v4l2_capability cap;
    if (xioctl(c->v4l2_fd, VIDIOC_QUERYCAP, &cap) < 0) { perror("QUERYCAP"); goto fail; }
    c->buf_type = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE)
                  ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;

    struct v4l2_format fmt = {0};
    fmt.type = c->buf_type;
    if (c->buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        fmt.fmt.pix_mp.width = CAM_W; fmt.fmt.pix_mp.height = CAM_H;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
        fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes = 1;
    } else {
        fmt.fmt.pix.width = CAM_W; fmt.fmt.pix.height = CAM_H;
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
    }
    if (xioctl(c->v4l2_fd, VIDIOC_S_FMT, &fmt) < 0) { perror("S_FMT"); goto fail; }

    int stride = (c->buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
                 ? (int)fmt.fmt.pix_mp.plane_fmt[0].bytesperline
                 : (int)fmt.fmt.pix.bytesperline;
    size_t drv_size = (c->buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
                      ? (size_t)fmt.fmt.pix_mp.plane_fmt[0].sizeimage
                      : (size_t)fmt.fmt.pix.sizeimage;
    if (stride < CAM_W) stride = CAM_W;

    size_t aligned_h = (size_t)((CAM_H + 15) & ~15);
    size_t alloc_sz  = (size_t)stride * aligned_h * 3 / 2;
    if (drv_size > alloc_sz) alloc_sz = drv_size;

    for (int i = 0; i < CAM_BUFS; i++) {
        if (alloc_cma_nv12(c->heap_fd, &c->cam[i], CAM_W, CAM_H, stride, alloc_sz) < 0) {
            perror("alloc cam"); goto fail;
        }
    }
    int work_heap = (c->sys_heap_fd >= 0) ? c->sys_heap_fd : c->heap_fd;
    for (int i = 0; i < 2; i++) {
        if (alloc_cma_nv12(work_heap, &c->wide[i], WIDE_W, WIDE_H, WIDE_W, 0) < 0) {
            perror("alloc wide"); goto fail;
        }
        if (alloc_cma_nv12(work_heap, &c->roi[i],  ROI_W,  ROI_H,  ROI_W,  0) < 0) {
            perror("alloc roi"); goto fail;
        }
    }

    struct v4l2_requestbuffers req = { .count = CAM_BUFS, .type = c->buf_type, .memory = V4L2_MEMORY_DMABUF };
    if (xioctl(c->v4l2_fd, VIDIOC_REQBUFS, &req) < 0 || req.count < CAM_BUFS) {
        perror("REQBUFS"); goto fail;
    }
    for (uint32_t i = 0; i < CAM_BUFS; i++) {
        if (qbuf_cam(c, i) < 0) { perror("QBUF"); goto fail; }
    }

    enum v4l2_buf_type t = c->buf_type;
    if (xioctl(c->v4l2_fd, VIDIOC_STREAMON, &t) < 0) { perror("STREAMON"); goto fail; }

    c->ping = 0;
    c->active = true;
    fprintf(stderr, "[tracker] Active: /dev/video11 1080p NV12 + cached RGA handles (stride=%d, work=%s)\n",
            stride, (c->sys_heap_fd >= 0) ? "cached-sys" : "uncached-cma");
    return 0;

fail:
    c->active = true;
    stop_capture(c);
    return -1;
}

/* ---------------- Vision Primitives (Fast Float + Integer) ---------------- */
static inline float sample_bilinear(const uint8_t *img, int w, int h, float x, float y) {
    if (x < 0.0f) x = 0.0f; else if (x > w - 1.001f) x = w - 1.001f;
    if (y < 0.0f) y = 0.0f; else if (y > h - 1.001f) y = h - 1.001f;
    int ix = (int)x, iy = (int)y;
    float fx = x - ix, fy = y - iy;
    const uint8_t *p = img + iy * w + ix;
    float v0 = p[0] + fx * (p[1] - p[0]);
    float v1 = p[w] + fx * (p[w + 1] - p[w]);
    return v0 + fy * (v1 - v0);
}

static bool lk_track_point(const uint8_t *prev, const uint8_t *curr, int w, int h,
                           float px, float py, float *cx, float *cy, int win_r) {
    float x = *cx, y = *cy;
    int ipx = (int)px, ipy = (int)py;
    if (ipx < win_r + 1 || ipx >= w - win_r - 1 || ipy < win_r + 1 || ipy >= h - win_r - 1) return false;
    if (win_r > 5) return false;

    float ix_arr[121], iy_arr[121], prev_arr[121];
    float gxx = 0, gxy = 0, gyy = 0;
    int n = 0;

    for (int dy = -win_r; dy <= win_r; dy++) {
        const uint8_t *r0 = prev + (ipy + dy) * w + ipx;
        for (int dx = -win_r; dx <= win_r; dx++) {
            float ix = 0.5f * ((float)r0[dx + 1] - (float)r0[dx - 1]);
            float iy = 0.5f * ((float)r0[dx + w] - (float)r0[dx - w]);
            ix_arr[n]   = ix;
            iy_arr[n]   = iy;
            prev_arr[n] = (float)r0[dx];
            gxx += ix * ix; gxy += ix * iy; gyy += iy * iy;
            n++;
        }
    }
    float det = gxx * gyy - gxy * gxy;
    if (det < 200.0f) return false;
    float inv_det = 1.0f / det;

    for (int it = 0; it < 4; it++) {
        if (x < win_r + 1 || x >= w - win_r - 1 || y < win_r + 1 || y >= h - win_r - 1) return false;
        int ix0 = (int)x, iy0 = (int)y;
        int fx_q = (int)((x - ix0) * 256.0f + 0.5f);
        int fy_q = (int)((y - iy0) * 256.0f + 0.5f);
        int w00 = (256 - fx_q) * (256 - fy_q);
        int w10 = fx_q * (256 - fy_q);
        int w01 = (256 - fx_q) * fy_q;
        int w11 = fx_q * fy_q;

        float bx = 0, by = 0;
        int k = 0;
        for (int dy = -win_r; dy <= win_r; dy++) {
            const uint8_t *cp = curr + (iy0 + dy) * w + ix0;
            for (int dx = -win_r; dx <= win_r; dx++, k++) {
                const uint8_t *p = cp + dx;
                int cur_q16 = w00 * p[0] + w10 * p[1] + w01 * p[w] + w11 * p[w + 1];
                float it_diff = (float)cur_q16 * (1.0f / 65536.0f) - prev_arr[k];
                bx += ix_arr[k] * it_diff;
                by += iy_arr[k] * it_diff;
            }
        }
        float vx = (gyy * bx - gxy * by) * inv_det;
        float vy = (gxx * by - gxy * bx) * inv_det;
        x -= vx; y -= vy;
        if (vx * vx + vy * vy < 0.02f) break;
    }
    *cx = x; *cy = y;
    return true;
}

static bool solve_3pt_affine(const float sx[3], const float sy[3],
                             const float dx[3], const float dy[3], float M[6]) {
    float det = sx[0]*(sy[1]-sy[2]) - sy[0]*(sx[1]-sx[2]) + (sx[1]*sy[2] - sx[2]*sy[1]);
    if (fabsf(det) < 1e-3f) return false;
    float id = 1.0f / det;
    float inv[9] = {
        (sy[1] - sy[2]) * id, (sy[2] - sy[0]) * id, (sy[0] - sy[1]) * id,
        (sx[2] - sx[1]) * id, (sx[0] - sx[2]) * id, (sx[1] - sx[0]) * id,
        (sx[1]*sy[2] - sx[2]*sy[1]) * id, (sx[2]*sy[0] - sx[0]*sy[2]) * id, (sx[0]*sy[1] - sx[1]*sy[0]) * id
    };
    M[0] = inv[0]*dx[0] + inv[1]*dx[1] + inv[2]*dx[2];
    M[1] = inv[3]*dx[0] + inv[4]*dx[1] + inv[5]*dx[2];
    M[2] = inv[6]*dx[0] + inv[7]*dx[1] + inv[8]*dx[2];
    M[3] = inv[0]*dy[0] + inv[1]*dy[1] + inv[2]*dy[2];
    M[4] = inv[3]*dy[0] + inv[4]*dy[1] + inv[5]*dy[2];
    M[5] = inv[6]*dy[0] + inv[7]*dy[1] + inv[8]*dy[2];
    return true;
}

static inline void compose_affine(const float A[6], const float B[6], float out[6]) {
    out[0] = A[0]*B[0] + A[1]*B[3];
    out[1] = A[0]*B[1] + A[1]*B[4];
    out[2] = A[0]*B[2] + A[1]*B[5] + A[2];
    out[3] = A[3]*B[0] + A[4]*B[3];
    out[4] = A[3]*B[1] + A[4]*B[4];
    out[5] = A[3]*B[2] + A[4]*B[5] + A[5];
}

static inline void invert_affine(const float M[6], float iM[6]) {
    float det = M[0]*M[4] - M[1]*M[3];
    float id = (fabsf(det) > 1e-4f) ? (1.0f / det) : 1.0f;
    iM[0] =  M[4]*id; iM[1] = -M[1]*id; iM[2] = (M[1]*M[5] - M[4]*M[2])*id;
    iM[3] = -M[3]*id; iM[4] =  M[0]*id; iM[5] = (M[3]*M[2] - M[0]*M[5])*id;
}

static void estimate_wide_gmc(const uint8_t *w_prev, const uint8_t *w_curr,
                              float tgt_x_1080, float tgt_y_1080, float tgt_r_1080,
                              float M_1080[6], float *out_scale) {
    M_1080[0] = 1; M_1080[1] = 0; M_1080[2] = 0;
    M_1080[3] = 0; M_1080[4] = 1; M_1080[5] = 0;
    *out_scale = 1.0f;

    const float sx_scale = (float)CAM_W / WIDE_W;
    const float sy_scale = (float)CAM_H / WIDE_H;

    float px_pts[15], py_pts[15], cx_pts[15], cy_pts[15];
    int n_pts = 0, still_pts = 0;
    int cell_w = WIDE_W / 5, cell_h = WIDE_H / 3;

    for (int gy = 0; gy < 3; gy++) {
        for (int gx = 0; gx < 5; gx++) {
            int x0 = gx * cell_w + 10, x1 = (gx + 1) * cell_w - 10;
            int y0 = gy * cell_h + 10, y1 = (gy + 1) * cell_h - 10;
            int best_x = -1, best_y = -1;
            float best_score = 400.0f;

            for (int y = y0; y < y1; y += 5) {
                for (int x = x0; x < x1; x += 5) {
                    float x1080 = x * sx_scale, y1080 = y * sy_scale;
                    if (fabsf(x1080 - tgt_x_1080) < tgt_r_1080 * 1.5f + 24.0f &&
                        fabsf(y1080 - tgt_y_1080) < tgt_r_1080 * 1.5f + 24.0f) {
                        continue;
                    }
                    const uint8_t *p = w_prev + y * WIDE_W + x;
                    float ix = (float)p[1] - (float)p[-1];
                    float iy = (float)p[WIDE_W] - (float)p[-WIDE_W];
                    float sc = ix * ix + iy * iy;
                    if (sc > best_score) { best_score = sc; best_x = x; best_y = y; }
                }
            }
            if (best_x >= 0) {
                float cx = (float)best_x, cy = (float)best_y;
                if (lk_track_point(w_prev, w_curr, WIDE_W, WIDE_H, (float)best_x, (float)best_y, &cx, &cy, 3)) {
                    float dx = cx - best_x, dy = cy - best_y;
                    float d2 = dx * dx + dy * dy;
                    if (d2 < 32.0f * 32.0f) {
                        if (d2 < 0.45f * 0.45f) still_pts++;
                        px_pts[n_pts] = (float)best_x * sx_scale;
                        py_pts[n_pts] = (float)best_y * sy_scale;
                        cx_pts[n_pts] = cx * sx_scale;
                        cy_pts[n_pts] = cy * sy_scale;
                        n_pts++;
                    }
                }
            }
        }
    }
    if (n_pts < 5 || (still_pts * 2 >= n_pts)) return;

    int best_inliers = -1;
    float best_M[6] = {1, 0, 0, 0, 1, 0};
    uint32_t rng = 0x12345678u;

    for (int it = 0; it < 20; it++) {
        int i0 = (rng = rng * 1664525u + 1013904223u) % n_pts;
        int i1 = (rng = rng * 1664525u + 1013904223u) % n_pts;
        int i2 = (rng = rng * 1664525u + 1013904223u) % n_pts;
        if (i0 == i1 || i1 == i2 || i0 == i2) continue;

        float sx3[3] = { px_pts[i0], px_pts[i1], px_pts[i2] };
        float sy3[3] = { py_pts[i0], py_pts[i1], py_pts[i2] };
        float dx3[3] = { cx_pts[i0], cx_pts[i1], cx_pts[i2] };
        float dy3[3] = { cy_pts[i0], cy_pts[i1], cy_pts[i2] };
        float M[6];
        if (!solve_3pt_affine(sx3, sy3, dx3, dy3, M)) continue;
        float det = M[0] * M[4] - M[1] * M[3];
        if (det < 0.85f || det > 1.18f) continue;

        int inliers = 0;
        for (int k = 0; k < n_pts; k++) {
            float ex = (M[0]*px_pts[k] + M[1]*py_pts[k] + M[2]) - cx_pts[k];
            float ey = (M[3]*px_pts[k] + M[4]*py_pts[k] + M[5]) - cy_pts[k];
            if (ex*ex + ey*ey < 16.0f) inliers++;
        }
        if (inliers > best_inliers) {
            best_inliers = inliers;
            memcpy(best_M, M, sizeof(M));
        }
    }

    if (best_inliers >= 4) {
        memcpy(M_1080, best_M, sizeof(best_M));
        float det = M_1080[0] * M_1080[4] - M_1080[1] * M_1080[3];
        float s = sqrtf(clampf(det, 0.85f, 1.15f));
        *out_scale = (fabsf(s - 1.0f) < 0.008f) ? 1.0f : s;
    }
}

/* ---------------- Weighted 16x16 Core + Ray Tables ---------------- */
static float g_win_w[TPL_SIZE * TPL_SIZE];
static float g_win_sum = 0.0f;
static float g_ray_cos[NUM_RAYS];
static float g_ray_sin[NUM_RAYS];

static void init_tables(void) {
    if (g_win_sum > 0.0f) return;
    float sum = 0.0f;
    for (int y = 0; y < TPL_SIZE; y++) {
        for (int x = 0; x < TPL_SIZE; x++) {
            // Proven v4 weighting: 2.0x on inner 8x8 core, 1.0x on outer ring
            float w = (x >= 4 && x < 12 && y >= 4 && y < 12) ? 2.0f : 1.0f;
            g_win_w[y * TPL_SIZE + x] = w;
            sum += w;
        }
    }
    g_win_sum = sum;
    for (int k = 0; k < NUM_RAYS; k++) {
        float ang = (2.0f * (float)M_PI * k) / NUM_RAYS;
        g_ray_cos[k] = cosf(ang);
        g_ray_sin[k] = sinf(ang);
    }
}

typedef struct {
    float   w_centered[TPL_SIZE * TPL_SIZE];
    float   mean;
    float   norm;
    uint8_t u8[TPL_SIZE * TPL_SIZE];
    int     u8_mean_64;
    bool    valid;
} fast_tpl_t;

typedef struct {
    bool     tracking;
    bool     has_prev;
    float    cx, cy;
    float    vx, vy;
    float    radius;
    float    rays[NUM_RAYS];

    // 5-frame ROI ring buffer (t, t-1, t-2, t-3, t-4) for Multi-Lag Motion
    uint8_t  hist_y[HIST_LEN][ROI_W * ROI_H];
    im_rect  hist_crop[HIST_LEN];
    float    hist_M[HIST_LEN][6]; // M_{slot-1 -> slot}
    int      hist_head;           // Index of most recent stored frame
    int      hist_count;

    fast_tpl_t tpl_dyn;
    fast_tpl_t tpl_key;
    uint8_t    dyn_raw[RAW_PATCH_SIZE * RAW_PATCH_SIZE];
    uint8_t    key_raw[RAW_PATCH_SIZE * RAW_PATCH_SIZE];
    int        key_crop_w;
    int        key_scaled_w;
    int        frames_since_key;

    bool     has_chroma;
    float    ref_u, ref_v;
    float    mot_area_ema;
    float    prev_ncc;
} tracker_state_t;

static void push_roi_history(tracker_state_t *ts, const uint8_t *roi_y, im_rect crop, const float M_1080[6]) {
    ts->hist_head = (ts->hist_head + 1) % HIST_LEN;
    memcpy(ts->hist_y[ts->hist_head], roi_y, ROI_W * ROI_H);
    ts->hist_crop[ts->hist_head] = crop;
    memcpy(ts->hist_M[ts->hist_head], M_1080, 6 * sizeof(float));
    if (ts->hist_count < HIST_LEN) ts->hist_count++;
}

static void build_tpl_from_u8(const uint8_t patch[TPL_SIZE * TPL_SIZE], fast_tpl_t *out) {
    memcpy(out->u8, patch, TPL_SIZE * TPL_SIZE);
    float wsum = 0.0f;
    for (int i = 0; i < TPL_SIZE * TPL_SIZE; i++) wsum += g_win_w[i] * (float)patch[i];
    float mean = wsum / g_win_sum;
    out->mean = mean;
    float n2 = 0.0f;
    for (int i = 0; i < TPL_SIZE * TPL_SIZE; i++) {
        float d = (float)patch[i] - mean;
        out->w_centered[i] = g_win_w[i] * d;
        n2 += g_win_w[i] * d * d;
    }
    out->norm = sqrtf(n2);
    out->valid = (out->norm > 25.0f);

    int s64 = 0;
    for (int y = 4; y < 12; y++)
        for (int x = 4; x < 12; x++)
            s64 += patch[y * TPL_SIZE + x];
    out->u8_mean_64 = s64 >> 6;
}

static void copy_raw_patch(const uint8_t *roi, float u_c, float v_c, uint8_t out_raw[RAW_PATCH_SIZE * RAW_PATCH_SIZE]) {
    int x0 = (int)roundf(u_c) - RAW_PATCH_SIZE / 2;
    int y0 = (int)roundf(v_c) - RAW_PATCH_SIZE / 2;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x0 + RAW_PATCH_SIZE > ROI_W) x0 = ROI_W - RAW_PATCH_SIZE;
    if (y0 + RAW_PATCH_SIZE > ROI_H) y0 = ROI_H - RAW_PATCH_SIZE;
    for (int y = 0; y < RAW_PATCH_SIZE; y++)
        memcpy(&out_raw[y * RAW_PATCH_SIZE], &roi[(y0 + y) * ROI_W + x0], RAW_PATCH_SIZE);
}

static bool capture_tpl_roi(const uint8_t *roi, float u_c, float v_c, fast_tpl_t *out) {
    int x0 = (int)roundf(u_c) - TPL_SIZE / 2;
    int y0 = (int)roundf(v_c) - TPL_SIZE / 2;
    if (x0 < 0 || y0 < 0 || x0 + TPL_SIZE > ROI_W || y0 + TPL_SIZE > ROI_H) return false;
    uint8_t tmp[TPL_SIZE * TPL_SIZE];
    for (int y = 0; y < TPL_SIZE; y++)
        memcpy(&tmp[y * TPL_SIZE], &roi[(y0 + y) * ROI_W + x0], TPL_SIZE);
    build_tpl_from_u8(tmp, out);
    return out->valid;
}

static void resample_tpl_from_raw(const uint8_t raw[RAW_PATCH_SIZE * RAW_PATCH_SIZE], float ratio, fast_tpl_t *out) {
    uint8_t tmp[TPL_SIZE * TPL_SIZE];
    float half = RAW_PATCH_SIZE * 0.5f;
    for (int y = 0; y < TPL_SIZE; y++) {
        for (int x = 0; x < TPL_SIZE; x++) {
            float sx = half + (x + 0.5f - TPL_SIZE * 0.5f) * ratio;
            float sy = half + (y + 0.5f - TPL_SIZE * 0.5f) * ratio;
            tmp[y * TPL_SIZE + x] = (uint8_t)clampf(sample_bilinear(raw, RAW_PATCH_SIZE, RAW_PATCH_SIZE, sx, sy), 0.0f, 255.0f);
        }
    }
    build_tpl_from_u8(tmp, out);
}

static float eval_weighted_ncc(const fast_tpl_t *t, const uint8_t *roi, int x0, int y0) {
    uint32_t s1_c = 0, s1_cc = 0, s1_ct = 0;
    uint32_t s2_c = 0, s2_cc = 0, s2_ct = 0;

    for (int y = 0; y < TPL_SIZE; y++) {
        const uint8_t *row  = roi + (y0 + y) * ROI_W + x0;
        const uint8_t *trow = t->u8 + y * TPL_SIZE;
        uint32_t rc = 0, rcc = 0, rct = 0;
        for (int x = 0; x < TPL_SIZE; x++) {
            uint32_t c = row[x];
            rc  += c;
            rcc += c * c;
            rct += c * trow[x];
        }
        s1_c += rc; s1_cc += rcc; s1_ct += rct;

        if (y >= 4 && y < 12) {
            uint32_t ic = 0, icc = 0, ict = 0;
            for (int x = 4; x < 12; x++) {
                uint32_t c = row[x];
                ic  += c;
                icc += c * c;
                ict += c * trow[x];
            }
            s2_c += ic; s2_cc += icc; s2_ct += ict;
        }
    }

    uint32_t swc  = s1_c + s2_c;
    uint32_t swcc = s1_cc + s2_cc;
    uint32_t swct = s1_ct + s2_ct;
    uint64_t var_num = (uint64_t)swcc * 320ULL - (uint64_t)swc * (uint64_t)swc;
    float var = (float)var_num * (1.0f / 320.0f);
    if (var < 10.0f) return -1.0f;

    float dot = (float)swct - t->mean * (float)swc;
    return dot / (sqrtf(var) * t->norm);
}

static float search_fast_ncc(const fast_tpl_t *t, const uint8_t *roi,
                             float pred_u, float pred_v, int search_r,
                             float *out_u, float *out_v) {
    if (!t->valid) return 0.0f;
    int cx0 = (int)roundf(pred_u) - TPL_SIZE / 2;
    int cy0 = (int)roundf(pred_v) - TPL_SIZE / 2;

    int top_sad[4] = { 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF };
    int top_x[4]   = { cx0, cx0, cx0, cx0 };
    int top_y[4]   = { cy0, cy0, cy0, cy0 };

    for (int dy = -search_r; dy <= search_r; dy += 2) {
        int y0 = cy0 + dy;
        if (y0 < 0 || y0 + TPL_SIZE > ROI_H) continue;
        for (int dx = -search_r; dx <= search_r; dx += 2) {
            int x0 = cx0 + dx;
            if (x0 < 0 || x0 + TPL_SIZE > ROI_W) continue;

            // Contiguous 8x8 inner core SAD (64 pixels, zero thin-edge aliasing)
            int csum = 0;
            for (int y = 4; y < 12; y++) {
                const uint8_t *row = roi + (y0 + y) * ROI_W + x0;
                for (int x = 4; x < 12; x++) csum += row[x];
            }
            int dc = (csum >> 6) - t->u8_mean_64;
            int sad = 0;
            for (int y = 4; y < 12; y++) {
                const uint8_t *row = roi + (y0 + y) * ROI_W + x0;
                const uint8_t *trow = t->u8 + y * TPL_SIZE;
                for (int x = 4; x < 12; x++) {
                    int d = (int)row[x] - (int)trow[x] - dc;
                    sad += (d < 0) ? -d : d;
                }
            }
            if (sad < top_sad[3]) {
                int pos = 3;
                while (pos > 0 && sad < top_sad[pos - 1]) {
                    top_sad[pos] = top_sad[pos - 1];
                    top_x[pos]   = top_x[pos - 1];
                    top_y[pos]   = top_y[pos - 1];
                    pos--;
                }
                top_sad[pos] = sad; top_x[pos] = x0; top_y[pos] = y0;
            }
        }
    }

    float best_ncc = -1.0f;
    int best_x = cx0, best_y = cy0;
    if (cx0 >= 0 && cy0 >= 0 && cx0 + TPL_SIZE <= ROI_W && cy0 + TPL_SIZE <= ROI_H) {
        best_ncc = eval_weighted_ncc(t, roi, cx0, cy0);
    }
    for (int k = 0; k < 4; k++) {
        if (top_sad[k] == 0x7FFFFFFF) break;
        float ncc = eval_weighted_ncc(t, roi, top_x[k], top_y[k]);
        if (ncc > best_ncc) { best_ncc = ncc; best_x = top_x[k]; best_y = top_y[k]; }
    }

    int fx0 = best_x, fy0 = best_y;
    for (int dy = -1; dy <= 1; dy++) {
        int y0 = fy0 + dy;
        if (y0 < 0 || y0 + TPL_SIZE > ROI_H) continue;
        for (int dx = -1; dx <= 1; dx++) {
            if (dx == 0 && dy == 0) continue;
            int x0 = fx0 + dx;
            if (x0 < 0 || x0 + TPL_SIZE > ROI_W) continue;
            float ncc = eval_weighted_ncc(t, roi, x0, y0);
            if (ncc > best_ncc) { best_ncc = ncc; best_x = x0; best_y = y0; }
        }
    }

    *out_u = (float)best_x + TPL_SIZE * 0.5f;
    *out_v = (float)best_y + TPL_SIZE * 0.5f;
    return best_ncc;
}

static void capture_chroma_sig(tracker_state_t *ts, const uint8_t *roi_nv12, float u_c, float v_c) {
    const uint8_t *uv = roi_nv12 + (ROI_W * ROI_H);
    int cx = (int)roundf(u_c), cy = (int)roundf(v_c);
    int su = 0, sv = 0, cnt = 0;
    for (int dy = -4; dy <= 4; dy += 2) {
        int y = cy + dy;
        if (y < 0 || y >= ROI_H) continue;
        for (int dx = -4; dx <= 4; dx += 2) {
            int x = cx + dx;
            if (x < 0 || x >= ROI_W) continue;
            int idx = (y >> 1) * ROI_W + (x & ~1);
            su += uv[idx]; sv += uv[idx + 1]; cnt++;
        }
    }
    if (cnt > 0) {
        ts->ref_u = (float)su / cnt;
        ts->ref_v = (float)sv / cnt;
        ts->has_chroma = true;
    }
}

static bool check_chroma_match(const tracker_state_t *ts, const uint8_t *roi_nv12, float u_c, float v_c) {
    if (!ts->has_chroma) return true;
    const uint8_t *uv = roi_nv12 + (ROI_W * ROI_H);
    int cx = (int)roundf(u_c), cy = (int)roundf(v_c);
    int su = 0, sv = 0, cnt = 0;
    for (int dy = -4; dy <= 4; dy += 2) {
        int y = cy + dy;
        if (y < 0 || y >= ROI_H) continue;
        for (int dx = -4; dx <= 4; dx += 2) {
            int x = cx + dx;
            if (x < 0 || x >= ROI_W) continue;
            int idx = (y >> 1) * ROI_W + (x & ~1);
            su += uv[idx]; sv += uv[idx + 1]; cnt++;
        }
    }
    if (cnt == 0) return false;
    float du = (float)su / cnt - ts->ref_u;
    float dv = (float)sv / cnt - ts->ref_v;
    return (du * du + dv * dv) < (26.0f * 26.0f);
}

static im_rect compute_adaptive_crop(float cx, float cy, float radius) {
    int size = (int)roundf(radius * 5.5f);
    if (size < 128) size = 128;
    if (size > CAM_H) size = CAM_H;
    size = (size + 3) & ~3;

    int x0 = ((int)roundf(cx) - size / 2) & ~1;
    int y0 = ((int)roundf(cy) - size / 2) & ~1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 + size > CAM_W) x0 = (CAM_W - size) & ~1;
    if (y0 + size > CAM_H) y0 = (CAM_H - size) & ~1;
    return (im_rect){ x0, y0, size, size };
}

typedef struct {
    double ncc_ms;
    double mot_ms;
    double lk_ms;
    double rays_ms;
    double scale_ms;
} roi_prof_t;

static void process_target_roi(tracker_state_t *ts, const uint8_t *roi_curr, im_rect curr_crop,
                               const float M_1080[6], float bg_scale,
                               int *out_mode, float *out_ncc, roi_prof_t *prof) {
    double t_a = now_ms();
    int prev_slot = ts->hist_head;
    const uint8_t *roi_prev = ts->hist_y[prev_slot];
    im_rect prev_crop = ts->hist_crop[prev_slot];

    // Rescale T_key if crop changed modestly since keyframe
    if (ts->tpl_key.valid && ts->key_scaled_w != curr_crop.width && ts->key_crop_w > 0) {
        float ratio = (float)curr_crop.width / (float)ts->key_crop_w;
        if (ratio >= 0.55f && ratio <= 1.85f) {
            resample_tpl_from_raw(ts->key_raw, ratio, &ts->tpl_key);
            ts->key_scaled_w = curr_crop.width;
        }
    }

    float pred_1080_x = M_1080[0]*ts->cx + M_1080[1]*ts->cy + M_1080[2] + ts->vx;
    float pred_1080_y = M_1080[3]*ts->cx + M_1080[4]*ts->cy + M_1080[5] + ts->vy;

    float inv_scale = (float)ROI_W / curr_crop.width;
    float pred_u = clampf((pred_1080_x - curr_crop.x) * inv_scale, 10.0f, ROI_W - 10.0f);
    float pred_v = clampf((pred_1080_y - curr_crop.y) * inv_scale, 10.0f, ROI_H - 10.0f);

    double t_ncc0 = now_ms();

    // 1. Fast SAD -> Weighted NCC Search on T_dyn
    float dyn_u = pred_u, dyn_v = pred_v;
    int sr = (ts->prev_ncc > 0.65f) ? 10 : 22;
    float dyn_ncc = search_fast_ncc(&ts->tpl_dyn, roi_curr, pred_u, pred_v, sr, &dyn_u, &dyn_v);
    if (sr < 22 && dyn_ncc < 0.62f) {
        dyn_ncc = search_fast_ncc(&ts->tpl_dyn, roi_curr, pred_u, pred_v, 22, &dyn_u, &dyn_v);
    }
    float key_ncc = 0.0f;

    int ku0 = (int)roundf(dyn_u) - TPL_SIZE / 2;
    int kv0 = (int)roundf(dyn_v) - TPL_SIZE / 2;
    if (ts->tpl_key.valid && ku0 >= 0 && kv0 >= 0 && ku0 + TPL_SIZE <= ROI_W && kv0 + TPL_SIZE <= ROI_H) {
        key_ncc = eval_weighted_ncc(&ts->tpl_key, roi_curr, ku0, kv0);
    }

    if (dyn_ncc < 0.52f && ts->tpl_key.valid) {
        float ku = pred_u, kv = pred_v;
        float kn = search_fast_ncc(&ts->tpl_key, roi_curr, ROI_W * 0.5f, ROI_H * 0.5f, 44, &ku, &kv);
        if (kn > dyn_ncc + 0.08f) {
            dyn_u = ku; dyn_v = kv; dyn_ncc = kn; key_ncc = kn;
        }
    }

    double t_mot0 = now_ms();
    if (prof) prof->ncc_ms += t_mot0 - t_ncc0;

    // 2. Multi-Lag Warped Motion (m1 for fast movers, m4 fallback ONLY for slow movers)
    float iM1[6], iM4[6];
    invert_affine(M_1080, iM1);
    float prev_inv_scale = (float)ROI_W / prev_crop.width;
    float curr_scale = (float)curr_crop.width / (float)ROI_W;

    // Pre-compose ROI(curr) -> 1080p -> 1080p(prev) -> ROI(prev) into a single Q16.16 affine transform
    float sc1 = curr_scale * prev_inv_scale;
    int32_t a0 = (int32_t)lroundf((iM1[0] * sc1) * 65536.0f);
    int32_t a1 = (int32_t)lroundf((iM1[1] * sc1) * 65536.0f);
    int32_t a2 = (int32_t)lroundf(((iM1[0] * curr_crop.x + iM1[1] * curr_crop.y + iM1[2] - prev_crop.x) * prev_inv_scale) * 65536.0f);
    int32_t a3 = (int32_t)lroundf((iM1[3] * sc1) * 65536.0f);
    int32_t a4 = (int32_t)lroundf((iM1[4] * sc1) * 65536.0f);
    int32_t a5 = (int32_t)lroundf(((iM1[3] * curr_crop.x + iM1[4] * curr_crop.y + iM1[5] - prev_crop.y) * prev_inv_scale) * 65536.0f);

    bool has_lag4 = (ts->hist_count >= HIST_LEN);
    int lag4_slot = (ts->hist_head + 2) % HIST_LEN;
    const uint8_t *roi_lag4 = ts->hist_y[lag4_slot];
    im_rect lag4_crop = ts->hist_crop[lag4_slot];
    float lag4_inv_scale = (float)ROI_W / lag4_crop.width;
    int32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0;

    if (has_lag4) {
        float M4[6], tmp[6];
        int s1 = ts->hist_head;
        int s2 = (ts->hist_head + 4) % HIST_LEN;
        int s3 = (ts->hist_head + 3) % HIST_LEN;
        compose_affine(M_1080, ts->hist_M[s1], tmp);
        compose_affine(tmp, ts->hist_M[s2], M4);
        compose_affine(M4, ts->hist_M[s3], tmp);
        invert_affine(tmp, iM4);

        float sc4 = curr_scale * lag4_inv_scale;
        b0 = (int32_t)lroundf((iM4[0] * sc4) * 65536.0f);
        b1 = (int32_t)lroundf((iM4[1] * sc4) * 65536.0f);
        b2 = (int32_t)lroundf(((iM4[0] * curr_crop.x + iM4[1] * curr_crop.y + iM4[2] - lag4_crop.x) * lag4_inv_scale) * 65536.0f);
        b3 = (int32_t)lroundf((iM4[3] * sc4) * 65536.0f);
        b4 = (int32_t)lroundf((iM4[4] * sc4) * 65536.0f);
        b5 = (int32_t)lroundf(((iM4[3] * curr_crop.x + iM4[4] * curr_crop.y + iM4[5] - lag4_crop.y) * lag4_inv_scale) * 65536.0f);
    }

    static uint8_t mot_map[ROI_W * ROI_H];
    static int8_t  gx_map[ROI_W * ROI_H];
    static int8_t  gy_map[ROI_W * ROI_H];

    const uint8_t *uv_curr = roi_curr + (ROI_W * ROI_H);
    float r_roi = clampf(ts->radius * inv_scale, 7.0f, 44.0f);
    float gate_u = (dyn_ncc > 0.55f) ? dyn_u : pred_u;
    float gate_v = (dyn_ncc > 0.55f) ? dyn_v : pred_v;
    float max_r  = r_roi * 1.55f + 10.0f;
    float r2_max = max_r * max_r;

    int u_min = (int)fmaxf(2.0f, gate_u - max_r);
    int u_max = (int)fminf((float)(ROI_W - 3), gate_u + max_r);
    int v_min = (int)fmaxf(2.0f, gate_v - max_r);
    int v_max = (int)fminf((float)(ROI_H - 3), gate_v + max_r);

    int span_w = u_max - u_min + 1;
    if (span_w > 0) {
        for (int v = v_min; v <= v_max; v++) {
            memset(&mot_map[v * ROI_W + u_min], 0, (size_t)span_w);
            memset(&gx_map[v * ROI_W + u_min],  0, (size_t)span_w);
            memset(&gy_map[v * ROI_W + u_min],  0, (size_t)span_w);
        }
    }

    int32_t gate_u_q1    = (int32_t)lroundf(gate_u * 2.0f);
    int32_t gate_v_q1    = (int32_t)lroundf(gate_v * 2.0f);
    int32_t r2_max_q2    = (int32_t)(r2_max * 4.0f);
    int32_t r2_core_q2   = (int32_t)((r_roi * r_roi + 64.0f) * 4.0f);
    int32_t inv_r2_q16   = (int32_t)((64.0f * 65536.0f) / r2_max);
    int     ref_u_i      = (int)lroundf(ts->ref_u);
    int     ref_v_i      = (int)lroundf(ts->ref_v);

    int32_t m1_sx_i = 0, m1_sy_i = 0, m1_mass_i = 0;
    int m1_px = 0, outer_mot_px = 0;

    for (int v = v_min; v <= v_max; v++) {
        int32_t dv_q1  = (v << 1) - gate_v_q1;
        int32_t dv2_q2 = dv_q1 * dv_q1;
        int32_t pu_q   = a0 * u_min + a1 * v + a2;
        int32_t pv_q   = a3 * u_min + a4 * v + a5;
        const uint8_t *uv_row = uv_curr + (v >> 1) * ROI_W;

        for (int u = u_min; u <= u_max; u++, pu_q += a0, pv_q += a3) {
            int32_t du_q1 = (u << 1) - gate_u_q1;
            int32_t d2_q2 = du_q1 * du_q1 + dv2_q2;
            if (d2_q2 >= r2_max_q2) continue;

            const uint8_t *p = roi_curr + v * ROI_W + u;
            int gx = ((int)p[1] - (int)p[-1]) >> 1;
            int gy = ((int)p[ROI_W] - (int)p[-ROI_W]) >> 1;
            gx_map[v * ROI_W + u] = (int8_t)(gx < -127 ? -127 : (gx > 127 ? 127 : gx));
            gy_map[v * ROI_W + u] = (int8_t)(gy < -127 ? -127 : (gy > 127 ? 127 : gy));
            int gmag = (gx < 0 ? -gx : gx) + (gy < 0 ? -gy : gy);

            int ix = pu_q >> 16, iy = pv_q >> 16;
            if (ix < 1 || ix >= ROI_W - 2 || iy < 1 || iy >= ROI_H - 2) continue;

            int fx = (pu_q >> 8) & 0xFF;
            int fy = (pv_q >> 8) & 0xFF;
            const uint8_t *rp = roi_prev + iy * ROI_W + ix;
            int v0 = ((int)rp[0] << 8) + fx * ((int)rp[1] - (int)rp[0]);
            int v1 = ((int)rp[ROI_W] << 8) + fx * ((int)rp[ROI_W + 1] - (int)rp[ROI_W]);
            int pred_q4 = (v0 + ((fy * (v1 - v0)) >> 8) + 8) >> 4;
            int diff_q4 = ((int)p[0] << 4) - pred_q4;
            if (diff_q4 < 0) diff_q4 = -diff_q4;

            int c1_q4 = diff_q4 - ((166 * gmag) >> 4) - 160;
            if (c1_q4 <= 0) continue;

            int c_w_q8 = 256;
            if (ts->has_chroma) {
                int uv_i = (u & ~1);
                int du_c = (int)uv_row[uv_i]     - ref_u_i;
                int dv_c = (int)uv_row[uv_i + 1] - ref_v_i;
                int duv2 = du_c * du_c + dv_c * dv_c;
                c_w_q8 = (duv2 < 900) ? (256 - ((duv2 * 73) >> 8)) : 13;
            }
            int val_q4 = (c1_q4 * c_w_q8) >> 8;
            int val_u8 = val_q4 >> 4;
            mot_map[v * ROI_W + u] = (uint8_t)(val_u8 > 255 ? 255 : val_u8);

            int sp_w_q8 = 256 - ((d2_q2 * inv_r2_q16) >> 16);
            int32_t w_q2 = (val_q4 * sp_w_q8) >> 10; // Q2
            if (d2_q2 < r2_core_q2) {
                m1_sx_i += u * w_q2;
                m1_sy_i += v * w_q2;
                m1_mass_i += w_q2;
                if (w_q2 > 8) m1_px++;
            } else if (c1_q4 > 96) {
                outer_mot_px++;
            }
        }
    }

    double m1_mass = (double)m1_mass_i * 0.25;
    bool   use_m1  = (m1_px >= 10 && m1_mass > 120.0);

    int32_t m4_sx_i = 0, m4_sy_i = 0, m4_mass_i = 0;
    int m4_px = 0;
    if (!use_m1 && has_lag4) {
        int32_t b0_2 = b0 * 2, b3_2 = b3 * 2;
        for (int v = v_min; v <= v_max; v += 2) {
            int32_t dv_q1  = (v << 1) - gate_v_q1;
            int32_t dv2_q2 = dv_q1 * dv_q1;
            int32_t qu_q   = b0 * u_min + b1 * v + b2;
            int32_t qv_q   = b3 * u_min + b4 * v + b5;
            const uint8_t *uv_row = uv_curr + (v >> 1) * ROI_W;

            for (int u = u_min; u <= u_max; u += 2, qu_q += b0_2, qv_q += b3_2) {
                int32_t du_q1 = (u << 1) - gate_u_q1;
                int32_t d2_q2 = du_q1 * du_q1 + dv2_q2;
                if (d2_q2 >= r2_core_q2) continue;

                int qx = qu_q >> 16, qy = qv_q >> 16;
                if (qx < 1 || qx >= ROI_W - 2 || qy < 1 || qy >= ROI_H - 2) continue;

                const uint8_t *p = roi_curr + v * ROI_W + u;
                int gx = ((int)p[1] - (int)p[-1]) >> 1;
                int gy = ((int)p[ROI_W] - (int)p[-ROI_W]) >> 1;
                int gmag = (gx < 0 ? -gx : gx) + (gy < 0 ? -gy : gy);

                int fx = (qu_q >> 8) & 0xFF;
                int fy = (qv_q >> 8) & 0xFF;
                const uint8_t *rq = roi_lag4 + qy * ROI_W + qx;
                int v0 = ((int)rq[0] << 8) + fx * ((int)rq[1] - (int)rq[0]);
                int v1 = ((int)rq[ROI_W] << 8) + fx * ((int)rq[ROI_W + 1] - (int)rq[ROI_W]);
                int pred_q4 = (v0 + ((fy * (v1 - v0)) >> 8) + 8) >> 4;
                int diff_q4 = ((int)p[0] << 4) - pred_q4;
                if (diff_q4 < 0) diff_q4 = -diff_q4;

                int c4_q4 = diff_q4 - (12 * gmag) - 224;
                if (c4_q4 <= 0) continue;

                int c_w_q8 = 256;
                if (ts->has_chroma) {
                    int uv_i = (u & ~1);
                    int du_c = (int)uv_row[uv_i]     - ref_u_i;
                    int dv_c = (int)uv_row[uv_i + 1] - ref_v_i;
                    int duv2 = du_c * du_c + dv_c * dv_c;
                    c_w_q8 = (duv2 < 900) ? (256 - ((duv2 * 73) >> 8)) : 13;
                }
                int sp_w_q8 = 256 - ((d2_q2 * inv_r2_q16) >> 16);
                int32_t w4_q2 = (((c4_q4 * c_w_q8) >> 8) * sp_w_q8) >> 10;
                m4_sx_i += u * w4_q2;
                m4_sy_i += v * w4_q2;
                m4_mass_i += w4_q2;
                if (w4_q2 > 8) m4_px++;
            }
        }
    }

    double m4_mass   = (double)m4_mass_i; // stride-2 (4x area) cancels Q2 (/4)
    bool   use_m4    = (!use_m1 && m4_px >= 3 && m4_mass > 160.0);
    bool   is_moving = (use_m1 || use_m4);
    int    local_mot_px = use_m1 ? m1_px : (m4_px * 4);
    double mot_sum_x = use_m1 ? ((double)m1_sx_i * 0.25) : (double)m4_sx_i;
    double mot_sum_y = use_m1 ? ((double)m1_sy_i * 0.25) : (double)m4_sy_i;
    double mot_mass  = use_m1 ? m1_mass : m4_mass;

    double t_lk0 = now_ms();
    if (prof) prof->mot_ms += t_lk0 - t_mot0;

    // 3. Tight 3x3 Internal LK Flow
    float step = clampf(r_roi * 0.45f, 2.5f, 6.0f);
    float vx_sum = 0, vy_sum = 0;
    int   lk_ok = 0;
    for (int gy = -1; gy <= 1; gy++) {
        for (int gx = -1; gx <= 1; gx++) {
            float tx1080 = ts->cx + (gx * step) / inv_scale;
            float ty1080 = ts->cy + (gy * step) / inv_scale;
            float pu = (tx1080 - prev_crop.x) * prev_inv_scale;
            float pv = (ty1080 - prev_crop.y) * prev_inv_scale;
            float cu = gate_u + gx * step, cv = gate_v + gy * step;
            if (lk_track_point(roi_prev, roi_curr, ROI_W, ROI_H, pu, pv, &cu, &cv, 3)) {
                float bg_u = (M_1080[0]*tx1080 + M_1080[1]*ty1080 + M_1080[2] - curr_crop.x) * inv_scale;
                float bg_v = (M_1080[3]*tx1080 + M_1080[4]*ty1080 + M_1080[5] - curr_crop.y) * inv_scale;
                float rvx = cu - bg_u, rvy = cv - bg_v;
                if (rvx*rvx + rvy*rvy < 20.0f * 20.0f) { vx_sum += rvx; vy_sum += rvy; lk_ok++; }
            }
        }
    }

    // 4. Anti-Decoy + Rotation/Scale Fusion
    bool area_spike = (ts->mot_area_ema > 20.0f) &&
                      ((float)(local_mot_px + outer_mot_px) > ts->mot_area_ema * 2.6f) &&
                      (outer_mot_px > local_mot_px);
    bool decoy_hit  = false;
    bool chroma_ok  = check_chroma_match(ts, roi_curr, dyn_u, dyn_v);

    float new_u = dyn_u, new_v = dyn_v;
    bool  allow_dyn_update = false;

    if (dyn_ncc < 0.45f) {
        if (is_moving && !area_spike) {
            float mot_u = (float)(mot_sum_x / mot_mass);
            float mot_v = (float)(mot_sum_y / mot_mass);
            if (check_chroma_match(ts, roi_curr, mot_u, mot_v)) {
                new_u = mot_u; new_v = mot_v;
                allow_dyn_update = true;
            } else {
                decoy_hit = true;
                new_u = pred_u; new_v = pred_v;
                ts->vx *= 0.65f; ts->vy *= 0.65f;
            }
        } else if (lk_ok >= 4 && check_chroma_match(ts, roi_curr, pred_u + vx_sum / lk_ok, pred_v + vy_sum / lk_ok)) {
            new_u = pred_u + (vx_sum / lk_ok);
            new_v = pred_v + (vy_sum / lk_ok);
            allow_dyn_update = true;
        } else {
            new_u = clampf((ts->cx - curr_crop.x) * inv_scale, 10.0f, ROI_W - 10.0f);
            new_v = clampf((ts->cy - curr_crop.y) * inv_scale, 10.0f, ROI_H - 10.0f);
            ts->vx *= 0.60f; ts->vy *= 0.60f;
        }
    } else if (is_moving && !area_spike) {
        float mot_u = (float)(mot_sum_x / mot_mass);
        float mot_v = (float)(mot_sum_y / mot_mass);
        float jump  = hypotf(mot_u - gate_u, mot_v - gate_v);

        if (dyn_ncc > 0.65f && jump > (r_roi * 0.75f + 6.0f)) {
            decoy_hit = true;
            new_u = dyn_u; new_v = dyn_v;
        } else if (dyn_ncc > 0.58f) {
            new_u = 0.75f * dyn_u + 0.25f * mot_u;
            new_v = 0.75f * dyn_v + 0.25f * mot_v;
        } else {
            new_u = mot_u; new_v = mot_v;
        }
        if (!decoy_hit && dyn_ncc > 0.58f && chroma_ok) allow_dyn_update = true;
        ts->mot_area_ema = (ts->mot_area_ema < 1.0f) ? (float)local_mot_px
                           : (0.9f * ts->mot_area_ema + 0.1f * local_mot_px);
    } else {
        if (area_spike && dyn_ncc > 0.55f) decoy_hit = true;
        if (lk_ok >= 4 && dyn_ncc >= 0.52f) {
            float lk_u = pred_u + (vx_sum / lk_ok);
            float lk_v = pred_v + (vy_sum / lk_ok);
            new_u = 0.78f * dyn_u + 0.22f * lk_u;
            new_v = 0.78f * dyn_v + 0.22f * lk_v;
        } else {
            new_u = dyn_u; new_v = dyn_v;
        }
        if (!decoy_hit && dyn_ncc > 0.62f && chroma_ok) allow_dyn_update = true;
    }

    double t_ray0 = now_ms();
    if (prof) prof->lk_ms += t_ray0 - t_lk0;

    // 5. Motion-Gated 36-Ray Silhouette (radius estimation only; edges gated by motion!)
    if (use_m1 && !decoy_hit) {
        int rmax = (int)clampf(r_roi * 1.5f + 8.0f, 10.0f, 48.0f);
        float r_sum = 0.0f;
        for (int k = 0; k < NUM_RAYS; k++) {
            float ca = g_ray_cos[k], sa = g_ray_sin[k];
            float best_r = ts->rays[k];
            float best_sc = -1e9f;
            for (int r = 4; r <= rmax; r++) {
                int u = (int)(new_u + ca * r + 0.5f);
                int v = (int)(new_v + sa * r + 0.5f);
                if (u <= u_min || u >= u_max || v <= v_min || v >= v_max) break;
                int uo = (int)(new_u + ca * (r + 3) + 0.5f);
                int vo = (int)(new_v + sa * (r + 3) + 0.5f);
                float m_in  = (float)mot_map[v * ROI_W + u];
                float m_out = (uo >= u_min && uo <= u_max && vo >= v_min && vo <= v_max)
                              ? (float)mot_map[vo * ROI_W + uo] : 0.0f;
                // Only let edges score where motion actually exists!
                float edge_n = (m_in > 3.0f)
                    ? fabsf((float)gx_map[v * ROI_W + u] * ca + (float)gy_map[v * ROI_W + u] * sa) : 0.0f;
                float sc = (m_in - 1.3f * m_out) + 0.35f * edge_n - 0.50f * fabsf((float)r - ts->rays[k]);
                if (sc > best_sc) { best_sc = sc; best_r = (float)r; }
            }
            ts->rays[k] = 0.75f * ts->rays[k] + 0.25f * best_r;
            r_sum += ts->rays[k];
        }
        float contour_r = clampf((r_sum / NUM_RAYS) / inv_scale, 7.0f, 420.0f);
        ts->radius = 0.90f * ts->radius + 0.10f * contour_r;
    }

    double t_scl0 = now_ms();
    if (prof) prof->rays_ms += t_scl0 - t_ray0;

    // 6. Fast 3-Scale Probe on T_dyn (handles close <-> far even when stopped!)
    int px0 = (int)roundf(new_u) - TPL_SIZE / 2;
    int py0 = (int)roundf(new_v) - TPL_SIZE / 2;
    if (ts->tpl_dyn.valid && !decoy_hit && px0 >= 0 && py0 >= 0 && px0 + TPL_SIZE <= ROI_W && py0 + TPL_SIZE <= ROI_H) {
        fast_tpl_t s_tpl;
        float ncc_100 = eval_weighted_ncc(&ts->tpl_dyn, roi_curr, px0, py0);
        resample_tpl_from_raw(ts->dyn_raw, 0.88f, &s_tpl);
        float ncc_088 = s_tpl.valid ? eval_weighted_ncc(&s_tpl, roi_curr, px0, py0) : -1.0f;
        resample_tpl_from_raw(ts->dyn_raw, 1.14f, &s_tpl);
        float ncc_114 = s_tpl.valid ? eval_weighted_ncc(&s_tpl, roi_curr, px0, py0) : -1.0f;

        if (ncc_114 > ncc_100 + 0.018f && ncc_114 > ncc_088) {
            ts->radius = clampf(ts->radius * 1.04f, 7.0f, 420.0f);
        } else if (ncc_088 > ncc_100 + 0.018f && ncc_088 > ncc_114) {
            ts->radius = clampf(ts->radius * 0.96f, 7.0f, 420.0f);
        } else if (bg_scale != 1.0f) {
            ts->radius = clampf(ts->radius * bg_scale, 7.0f, 420.0f);
        }
    }

    if (allow_dyn_update) {
        capture_tpl_roi(roi_curr, new_u, new_v, &ts->tpl_dyn);
        copy_raw_patch(roi_curr, new_u, new_v, ts->dyn_raw);

        ts->frames_since_key++;
        bool scale_changed = (ts->key_crop_w > 0) &&
            (curr_crop.width >= ts->key_crop_w * 1.35f || curr_crop.width <= ts->key_crop_w * 0.74f);
        if (!ts->tpl_key.valid || (scale_changed && dyn_ncc > 0.70f) ||
            (ts->frames_since_key >= 45 && dyn_ncc > 0.78f && key_ncc > 0.55f)) {
            capture_tpl_roi(roi_curr, new_u, new_v, &ts->tpl_key);
            copy_raw_patch(roi_curr, new_u, new_v, ts->key_raw);
            ts->key_crop_w = curr_crop.width;
            ts->key_scaled_w = curr_crop.width;
            ts->frames_since_key = 0;
        }
    }

    float new_cx = curr_crop.x + new_u / inv_scale;
    float new_cy = curr_crop.y + new_v / inv_scale;
    if (dyn_ncc >= 0.45f || allow_dyn_update) {
        float inst_vx = new_cx - (M_1080[0]*ts->cx + M_1080[1]*ts->cy + M_1080[2]);
        float inst_vy = new_cy - (M_1080[3]*ts->cx + M_1080[4]*ts->cy + M_1080[5]);
        ts->vx = 0.55f * ts->vx + 0.45f * clampf(inst_vx, -30.0f, 30.0f);
        ts->vy = 0.55f * ts->vy + 0.45f * clampf(inst_vy, -30.0f, 30.0f);
    }
    ts->cx = clampf(new_cx, 4.0f, CAM_W - 4.0f);
    ts->cy = clampf(new_cy, 4.0f, CAM_H - 4.0f);

    if (prof) prof->scale_ms += now_ms() - t_scl0;

    *out_mode = decoy_hit ? 2 : (is_moving ? 1 : 0);
    *out_ncc  = dyn_ncc;

    ts->prev_ncc = dyn_ncc;
}

static void send_target_udp(int sock, const struct sockaddr_in *tx, float cx, float cy, bool visible) {
    uint16_t rx = 0, ry = 0;
    if (visible) {
        rx = (uint16_t)lroundf(clampf(cx / CAM_W, 0.0f, 1.0f) * 65535.0f);
        ry = (uint16_t)lroundf(clampf(cy / CAM_H, 0.0f, 1.0f) * 65535.0f);
        if (rx == 0 && ry == 0) rx = 1;
    }
    uint8_t pkt[4] = { (uint8_t)(rx >> 8), (uint8_t)(rx & 0xFF), (uint8_t)(ry >> 8), (uint8_t)(ry & 0xFF) };
    sendto(sock, pkt, 4, 0, (const struct sockaddr *)tx, sizeof(*tx));
}

int main(void) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    init_tables();

    int udp = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in rx_addr = {
        .sin_family = AF_INET, .sin_port = htons(UDP_RX_PORT), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)
    };
    struct sockaddr_in tx_addr = {
        .sin_family = AF_INET, .sin_port = htons(UDP_TX_PORT), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)
    };
    if (bind(udp, (struct sockaddr *)&rx_addr, sizeof(rx_addr)) < 0) {
        perror("bind 14602");
        return 1;
    }

    tracker_state_t ts = {0};

    fprintf(stderr, "[tracker v5] Ready & Sleeping (0%% CPU) waiting for Mac click on UDP %d...\n", UDP_RX_PORT);

    static uint8_t s_wide_y[2][WIDE_W * WIDE_H];
    static uint8_t s_roi_nv12[ROI_W * ROI_H * 3 / 2];

    uint32_t frm_cnt = 0;
    double   last_log_ms = now_ms();
    double   sum_rgaw_ms = 0, sum_rgar_ms = 0;
    double   sum_copy_ms = 0, sum_gmc_ms = 0;
    roi_prof_t sum_prof = {0};

    capture_ctx_t cap = { .heap_fd = -1, .sys_heap_fd = -1, .v4l2_fd = -1 };

    while (!g_quit) {
        struct pollfd pfds[2];
        int nfds = 1;
        pfds[0] = (struct pollfd){ .fd = udp, .events = POLLIN };
        if (cap.active) {
            pfds[1] = (struct pollfd){ .fd = cap.v4l2_fd, .events = POLLIN };
            nfds = 2;
        }

        int ret = poll(pfds, (nfds_t)nfds, cap.active ? 100 : -1);
        if (ret < 0) continue;

        /* 1. Drain any incoming click commands from crsf_mux */
        if (pfds[0].revents & POLLIN) {
            uint8_t cmd[16];
            ssize_t r;
            while ((r = recv(udp, cmd, sizeof(cmd), MSG_DONTWAIT)) > 0) {
                if (r < 4) continue;
                uint16_t raw_x = ((uint16_t)cmd[0] << 8) | cmd[1];
                uint16_t raw_y = ((uint16_t)cmd[2] << 8) | cmd[3];

                if (raw_x == 0 && raw_y == 0) {
                    memset(&ts, 0, sizeof(ts));
                    send_target_udp(udp, &tx_addr, 0, 0, false);
                    stop_capture(&cap);
                } else {
                    if (!cap.active && start_capture(&cap) < 0) continue;
                    memset(&ts, 0, sizeof(ts));
                    ts.tracking = true;
                    ts.cx = ((float)raw_x / 65535.0f) * CAM_W;
                    ts.cy = ((float)raw_y / 65535.0f) * CAM_H;
                    ts.radius = 12.0f;
                    for (int k = 0; k < NUM_RAYS; k++) ts.rays[k] = 12.0f;
                    fprintf(stderr, "[tracker] Click locked at (%.1f, %.1f) in 1080p\n", ts.cx, ts.cy);
                    last_log_ms = now_ms();
                    frm_cnt = 0;
                    sum_rgaw_ms = sum_rgar_ms = sum_copy_ms = sum_gmc_ms = 0;
                    memset(&sum_prof, 0, sizeof(sum_prof));
                }
            }
        }

        if (!cap.active || !ts.tracking || nfds < 2 || !(pfds[1].revents & POLLIN)) continue;

        /* 2. Dequeue 1080p NV12 frame from /dev/video11 */
        struct v4l2_buffer buf = {0};
        struct v4l2_plane  pl  = {0};
        buf.type = cap.buf_type;
        buf.memory = V4L2_MEMORY_DMABUF;
        if (cap.buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            buf.m.planes = &pl; buf.length = 1;
        }
        if (xioctl(cap.v4l2_fd, VIDIOC_DQBUF, &buf) < 0) continue;

        int idx = (int)buf.index;
        int cur = cap.ping;
        int prv = 1 - cur;

        double t0 = now_ms();

        /* 3. RGA Hardware Pass 1 (Wide) + Pass 2 (ROI) */
        rga_buffer_t src_rga  = rga_wrap_img(&cap.cam[idx]);
        rga_buffer_t wide_rga = rga_wrap_img(&cap.wide[cur]);
        rga_buffer_t roi_rga  = rga_wrap_img(&cap.roi[cur]);

        im_rect curr_crop = compute_adaptive_crop(ts.cx, ts.cy, ts.radius);
        rga_buffer_t pat  = {0};
        im_rect drect     = { 0, 0, ROI_W, ROI_H };
        im_rect prect     = {0};

        static bool use_y400 = true;
        IM_STATUS st_w = IM_STATUS_SUCCESS;
        if (use_y400) {
            st_w = imresize_t(rga_wrap_y400(&cap.cam[idx]), rga_wrap_y400(&cap.wide[cur]),
                            0, 0, IM_INTERP_DEFAULT, 1);
            if (st_w != IM_STATUS_SUCCESS) {
                fprintf(stderr, "[tracker] Y400 imresize failed (%d: %s), falling back to NV12\n",
                        st_w, imStrError(st_w));
                use_y400 = false;
            }
        }
        if (!use_y400) {
            imresize_t(src_rga, wide_rga, 0, 0, IM_INTERP_DEFAULT, 1);
        }

        double t1 = now_ms();
        improcess(src_rga, roi_rga, pat, curr_crop, drect, prect, IM_SYNC);
        qbuf_cam(&cap, (uint32_t)idx);
        double t2 = now_ms();

        /* 4. Sync Cache (Zero-Copy on /dev/dma_heap/system, Fallback memcpy on CMA) */
        dmabuf_sync_cpu(cap.wide[cur].fd, true);
        dmabuf_sync_cpu(cap.roi[cur].fd,  true);

        const uint8_t *wide_cur_y = cap.wide[cur].map;
        const uint8_t *wide_prv_y = cap.wide[prv].map;
        const uint8_t *roi_cur    = cap.roi[cur].map;

        if (cap.sys_heap_fd < 0) {
            memcpy(s_wide_y[cur], cap.wide[cur].map, WIDE_W * WIDE_H);
            memcpy(s_roi_nv12,    cap.roi[cur].map,  ROI_W * ROI_H * 3 / 2);
            dmabuf_sync_cpu(cap.wide[cur].fd, false);
            dmabuf_sync_cpu(cap.roi[cur].fd,  false);
            wide_cur_y = s_wide_y[cur];
            wide_prv_y = s_wide_y[prv];
            roi_cur    = s_roi_nv12;
        }
        double t3 = now_ms();

        int   trk_mode  = 0;
        float ncc_score = 0.0f;
        float M_1080[6] = { 1, 0, 0, 0, 1, 0 }, bg_scale = 1.0f;
        double t_gmc = t3;

        if (!ts.has_prev) {
            float inv_s = (float)ROI_W / curr_crop.width;
            float u0 = (ts.cx - curr_crop.x) * inv_s;
            float v0 = (ts.cy - curr_crop.y) * inv_s;
            capture_tpl_roi(roi_cur, u0, v0, &ts.tpl_dyn);
            copy_raw_patch(roi_cur, u0, v0, ts.dyn_raw);
            ts.tpl_key = ts.tpl_dyn;
            memcpy(ts.key_raw, ts.dyn_raw, sizeof(ts.key_raw));
            ts.key_crop_w = curr_crop.width;
            ts.key_scaled_w = curr_crop.width;
            capture_chroma_sig(&ts, roi_cur, u0, v0);
            ts.has_prev = true;
        } else {
            estimate_wide_gmc(wide_prv_y, wide_cur_y, ts.cx, ts.cy, ts.radius, M_1080, &bg_scale);
            t_gmc = now_ms();
            process_target_roi(&ts, roi_cur, curr_crop, M_1080, bg_scale, &trk_mode, &ncc_score, &sum_prof);
        }
        push_roi_history(&ts, roi_cur, curr_crop, M_1080);

        if (cap.sys_heap_fd >= 0) {
            dmabuf_sync_cpu(cap.wide[cur].fd, false);
            dmabuf_sync_cpu(cap.roi[cur].fd,  false);
        }
        double t4 = now_ms();

        sum_rgaw_ms += (t1 - t0);
        sum_rgar_ms += (t2 - t1);
        sum_copy_ms += (t3 - t2);
        sum_gmc_ms  += (t_gmc - t3);
        frm_cnt++;
        cap.ping = prv;

        /* 5. Send tracked crosshair back to Mac via crsf_mux (~30 Hz at 60 fps) */
        if ((frm_cnt & 1U) == 0) {
            send_target_udp(udp, &tx_addr, ts.cx, ts.cy, true);
        }

        if (t4 - last_log_ms >= 2000.0) {
            double dt_s = (t4 - last_log_ms) / 1000.0;
            double n = (double)frm_cnt;
            const char *mstr = (trk_mode == 2) ? "DCY" : (trk_mode == 1 ? "MOV" : "STP");
            fprintf(stderr,
                "[tracker] %.1f fps | rga=(w:%.2f r:%.2f) cp=%.2f gmc=%.2f | "
                "roi=(ncc:%.2f mot:%.2f lk:%.2f ray:%.2f scl:%.2f) | %s ncc=%.2f pos=(%.0f,%.0f) r=%.0f\n",
                frm_cnt / dt_s,
                sum_rgaw_ms / n, sum_rgar_ms / n, sum_copy_ms / n, sum_gmc_ms / n,
                sum_prof.ncc_ms / n, sum_prof.mot_ms / n, sum_prof.lk_ms / n,
                sum_prof.rays_ms / n, sum_prof.scale_ms / n,
                mstr, ncc_score, ts.cx, ts.cy, ts.radius);
            frm_cnt = 0;
            sum_rgaw_ms = sum_rgar_ms = sum_copy_ms = sum_gmc_ms = 0;
            memset(&sum_prof, 0, sizeof(sum_prof));
            last_log_ms = t4;
        }
    }

    stop_capture(&cap);
    close(udp);
    return 0;
}