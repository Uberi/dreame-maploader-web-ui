// vacuumcam: stream the front camera of an Allwinner-based robot vacuum (tested
// on a Dreame L10s Ultra, product "r2228", SoC sun50iw10) as raw H.264 over TCP.
//
// Pipeline:
//
//   /dev/video0 (ov8856 sensor via the sunxi-vin V4L2 driver, NV21 frames)
//     -> copy into encoder input buffers
//     -> CedarC hardware H.264 encoder (libvencoder.so, shipped in stock firmware)
//     -> Annex-B H.264 byte stream to every TCP client on port 6969
//
// A consumer such as go2rtc (`tcp://127.0.0.1:6969`) turns that into WebRTC/MSE/RTSP.
//
// BACKGROUND
//
// This replaces the older vacuumstreamer setup (https://github.com/tihmstar/vacuumstreamer),
// which ran a prebuilt `video_monitor` binary taken from an older Dreame firmware, under an
// LD_PRELOAD shim that hijacked its Agora RTC SDK calls. That binary needs
// `libtrecorder.so` (Allwinner's "TRecorder" from the Tina Linux SDK), which newer
// firmware no longer ships. Disassembling libtrecorder showed it is a thin wrapper:
// it captures with plain V4L2 ioctls and encodes with libvencoder, and libvencoder IS
// still in the firmware. So we do the same thing directly. The only non-free code
// left is what the stock firmware already contains.
//
// WHERE THE NUMBERS COME FROM
//
// Nothing here comes from vendor headers. Every vendor struct layout and constant
// below was checked against how the firmware's OWN code calls these functions:
//
//   * V4L2 setup sequence: libtrecorder.so `VportInit` (firmware 2024-07, offset
//     0x14380). Its ioctl numbers decode to QUERYCAP, S_INPUT(0), ENUM_FMT/TRY_FMT
//     with buffer type 9 (VIDEO_CAPTURE_MPLANE), S_PARM (timeperframe = 1/fps), S_FMT,
//     then REQBUFS/QUERYBUF with V4L2_MEMORY_MMAP.
//   * Encoder struct layouts, parameter indices and default values:
//     libawrecorder.so (still in current firmware), function `EncDataCompSetCallback`
//     around offsets 0x53f8-0x5790 and `VideoEncodeCompInputBuffer` around 0x6150-0x6224.
//     These agree with the public CedarC headers (e.g. github.com/aodzip/libcedarc,
//     include/vencoder.h); the firmware's library reports itself as CedarC-v1.2.0.
//   * Resolution, frame rate and pixel format: the stock `recorder.cfg` for camera 0
//     (video_width=864, video_height=480, video_framerate=15, video_format=YVU420SP).
//
// BUILD
//
// Cross-compile with glibc 2.17 symbol versions (the robot has glibc 2.23) using ./build.sh.
// It links against stub versions of libvencoder.so/libMemAdapter.so, which have the same
// sonames and export the same function names but contain no vendor code. The linker
// only records that the binary needs those libraries, and at runtime the robot's real
// copies are loaded from /usr/lib. This works because the real libraries don't use symbol
// versioning, so nothing about them needs to match beyond the names.
//
// RUN
//
//   vacuumcam [-d /dev/video0] [-p 6969] [-W 864] [-H 480] [-f 15] [-b 1000000] [-g 15]
//
// Logs go to stderr. libvencoder prints a lot of debug output on stdout, so
// redirect stdout to /dev/null. It also warns that it "cannot open
// /data/config/video_monitor/cedarc.conf"; that file only holds optional tuning
// overrides, and the defaults are fine.
#define _GNU_SOURCE  // for accept4()
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

// =============================================================================
// Minimal declarations for the CedarC encoder (libvencoder.so v1.2.x)
// =============================================================================
//
// We declare only what we use. Each struct gets generous zero padding at the end: the
// library may define a longer version of a struct than we do, and it is allowed to read
// or write those extra trailing fields. Only the leading fields need to match, and
// those are the ones verified against libawrecorder (offsets in the comments).

enum { VENC_CODEC_H264 = 0 };     // first entry of VENC_CODEC_TYPE
enum { VENC_PIXEL_YVU420SP = 1 }; // = NV21 (Y plane, then interleaved V/U); 0 would be NV12

// Parameter indices for VideoEncSetParameter/VideoEncGetParameter. libawrecorder
// passes exactly these values in w1 at its call sites.
enum {
    VENC_IndexParamIfilter = 0x3,       // in-loop/pre-filter toggle; stock sets 0
    VENC_IndexParamRotation = 0x4,      // encoder-side rotation; stock sets 0
    VENC_IndexParamSetVbvSize = 0xf,    // bitstream output buffer size in bytes
    VENC_IndexParamSetPSkip = 0x12,     // P-skip mode; stock sets 0
    VENC_IndexParamH264Param = 0x100,   // VencH264Param (profile, bitrate, GOP, ...)
    VENC_IndexParamH264SPSPPS = 0x101,  // get: SPS+PPS headers as VencHeaderData
};
// Set in VencOutputBuffer.nFlag when the frame is an IDR (key) frame.
#define VENC_BUFFERFLAG_KEYFRAME 0x1

// Memory allocator ops (ION/DMA-buf). The encoder needs physically contiguous
// buffers; it allocates them itself through this table. We only call open/close.
struct ScMemOpsS { int (*open)(void); void (*close)(void); /* more members; unused */ };

// Passed to VideoEncInit. libawrecorder builds it at sp+0x60 and zeroes 64 bytes.
typedef struct {
    unsigned char bEncH264Nalu;      // +0   0 = normal frame output
    unsigned int nInputWidth;        // +4
    unsigned int nInputHeight;       // +8
    unsigned int nDstWidth;          // +12  same as input: no scaling
    unsigned int nDstHeight;         // +16
    unsigned int nStride;            // +20  libawrecorder: (width + 15) & ~15
    int eInputFormat;                // +24  VENC_PIXEL_*
    struct ScMemOpsS *memops;        // +32
    void *veOpsS;                    // +40  NULL = library default
    void *pVeOpsSelf;                // +48
    unsigned char bOnlyWbFlag;       // +56
    unsigned char pad[64];
} VencBaseConfig;

// Passed with VENC_IndexParamH264Param. libawrecorder memsets 208 bytes at sp+0xa0,
// then fills in the fields below; we match that size exactly.
typedef struct {
    int nProfile, nLevel;            // +0, +4    stock: 77 (Main), 31 (level 3.1)
    int bEntropyCodingCABAC;         // +8        stock: 1
    int nMaxqp, nMinqp;              // +12, +16  stock: 40, 10
    int nFramerate;                  // +20       fps
    int nBitrate;                    // +24       bits per second
    int nMaxKeyInterval;             // +28       IDR interval in frames
    unsigned char pad[208 - 32];
} VencH264Param;

// One encoder input frame. Filled in by GetOneAllocInputBuffer; libawrecorder copies Y
// to pAddrVirY (+40) and the chroma plane to pAddrVirC (+48), and stores the
// timestamp at nPts (+8).
typedef struct {
    unsigned long nID;               // +0
    long long nPts;                  // +8   microseconds
    unsigned int nFlag;              // +16
    unsigned char *pAddrPhyY, *pAddrPhyC;  // +24, +32 (physical; the encoder uses these)
    unsigned char *pAddrVirY, *pAddrVirC;  // +40, +48 (CPU-mapped; we write these)
    int bEnableCorp;                 // +56  crop disabled
    unsigned char pad[512];          // crop rect, ROI, ISP fields... all left zero
} VencInputBuffer;

// One encoded frame. The bitstream lives in a ring buffer, so a frame that wraps around
// the end comes back as two pieces (pData0/nSize0 + pData1/nSize1).
typedef struct {
    int nID;
    long long nPts;
    unsigned int nFlag;              // VENC_BUFFERFLAG_KEYFRAME
    unsigned int nSize0, nSize1;
    unsigned char *pData0, *pData1;
    unsigned char pad[512];          // FrameInfo (QP stats etc.) and later additions
} VencOutputBuffer;

// libawrecorder at sp+0x50: {count, Y-plane bytes, chroma bytes}.
typedef struct { unsigned int nBufferNum, nSizeY, nSizeC; } VencAllocateBufferParam;
typedef struct { unsigned char *pBuffer; unsigned int nLength; } VencHeaderData;

typedef void VideoEncoder;
VideoEncoder *VideoEncCreate(int codec);
void VideoEncDestroy(VideoEncoder *);
int VideoEncInit(VideoEncoder *, VencBaseConfig *);
int VideoEncSetParameter(VideoEncoder *, int idx, void *);
int VideoEncGetParameter(VideoEncoder *, int idx, void *);
int AllocInputBuffer(VideoEncoder *, VencAllocateBufferParam *);
int GetOneAllocInputBuffer(VideoEncoder *, VencInputBuffer *);
int FlushCacheAllocInputBuffer(VideoEncoder *, VencInputBuffer *);
int ReturnOneAllocInputBuffer(VideoEncoder *, VencInputBuffer *);
int AddOneInputBuffer(VideoEncoder *, VencInputBuffer *);
int AlreadyUsedInputBuffer(VideoEncoder *, VencInputBuffer *);
int VideoEncodeOneFrame(VideoEncoder *);
int GetOneBitstreamFrame(VideoEncoder *, VencOutputBuffer *);
int FreeOneBitStreamFrame(VideoEncoder *, VencOutputBuffer *);
// Exported by libMemAdapter.so. Older CedarC releases called this
// GetMemAdapterOpsS, which is why old binaries such as libtrecorder need a shim.
struct ScMemOpsS *MemAdapterGetOpsS(void);

// =============================================================================
// Configuration / logging
// =============================================================================

// Defaults:
//  - 864x480 @ 15 fps: the stock recorder.cfg for this camera. 864 and 480 are both
//    multiples of 16, so no padding is needed for the encoder's 16x16 macroblocks.
//  - 1 Mbit/s: a little above the stock 600 kbit/s. It looks noticeably better
//    when driving around, and is still tiny on a LAN/Tailscale link.
//  - GOP 15: one keyframe per second. New clients must wait for a keyframe before
//    they can decode anything, so this bounds the startup delay to about 1 s
//    (stock libawrecorder also uses 15).
static const char *dev = "/dev/video0";  // front RGB camera; the robot's own `ava`
                                         // process uses /dev/video2 (line laser)
static int port = 6969, W = 864, H = 480, FPS = 15, BITRATE = 1000000, GOP = 15;
static volatile sig_atomic_t quit;

static void logf_(const char *fmt, ...) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm; localtime_r(&ts.tv_sec, &tm);
    fprintf(stderr, "%02d:%02d:%02d vacuumcam: ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
}

// =============================================================================
// TCP clients
// =============================================================================
//
// Each client gets the raw Annex-B stream. A client may join mid-stream, so it is
// marked need_key and gets nothing until the next keyframe. That keyframe is
// preceded by SPS/PPS, so the client's decoder can initialize from its first byte.

#define MAXC 8  // more than enough for go2rtc plus a few ad-hoc ffplay/ffprobe sessions
static struct { int fd; int need_key; } cl[MAXC];
static int ncl;

static void drop_client(int i, const char *why) {
    logf_("client %d disconnected (%s)", cl[i].fd, why);
    close(cl[i].fd);
    cl[i] = cl[--ncl];
}

// Send one encoded frame to every client that is ready for it, with SPS/PPS in front of
// keyframes. Sends never block: one slow client must not stall the camera for everyone.
// If the kernel can't take the whole frame at once (the 1 MiB send buffer is full,
// about 8 s of video at 1 Mbit/s), the client is dropped. Sending part of a frame
// would corrupt that client's stream, and a client that far behind isn't useful for
// remote control anyway. go2rtc reconnects on its own.
static void send_frame(const unsigned char *hdr, size_t hlen, const unsigned char *a, size_t alen,
                       const unsigned char *b, size_t blen, int key) {
    for (int i = ncl - 1; i >= 0; i--) {
        if (cl[i].need_key && !key) continue;
        struct iovec iov[3] = {{(void *)hdr, key ? hlen : 0}, {(void *)a, alen}, {(void *)b, blen}};
        struct msghdr m = {.msg_iov = iov, .msg_iovlen = 3};
        size_t want = (key ? hlen : 0) + alen + blen;
        ssize_t n = sendmsg(cl[i].fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n != (ssize_t)want) { drop_client(i, n < 0 ? strerror(errno) : "slow reader"); continue; }
        cl[i].need_key = 0;
    }
}

// =============================================================================
// Camera (V4L2)
// =============================================================================
//
// sunxi-vin only implements the multi-planar API (V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE),
// even for formats such as NV21 that are really one contiguous plane. That is why
// generic tools that only speak single-planar V4L2 (including go2rtc's built-in v4l2:
// source) see no usable device here.

#define NBUF 4  // stock recorder.cfg uses video_buf_num=3; one extra gives the encoder slack
#define BT V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
static int vfd = -1;
static void *vmem[NBUF];
static unsigned vlen[NBUF], nvbuf;
static unsigned ystride;  // bytes per row in the captured frame (864 here: no padding)

static int cam_open(void) {
    vfd = open(dev, O_RDWR | O_CLOEXEC);
    if (vfd < 0) { logf_("open %s: %s", dev, strerror(errno)); return -1; }
    // sunxi-vin needs an input selected before formats can be negotiated; input 0
    // is the sensor wired to this node. Opening the device and selecting the input is
    // also what powers the sensor on (dmesg: "[ov8856_mipi]PWR_ON"); closing the
    // device powers it off again.
    int input = 0;
    if (ioctl(vfd, VIDIOC_S_INPUT, &input) < 0) { logf_("S_INPUT: %s", strerror(errno)); return -1; }
    // Frame rate. libtrecorder does this before S_FMT, so we do too. Failure is not
    // fatal: the sensor then just runs at its default rate.
    struct v4l2_streamparm parm = {.type = BT};
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = FPS;
    if (ioctl(vfd, VIDIOC_S_PARM, &parm) < 0) logf_("S_PARM: %s (continuing)", strerror(errno));
    // NV21 is what the stock config uses (YVU420SP), and the encoder takes it natively,
    // so no conversion is needed.
    struct v4l2_format f = {.type = BT};
    f.fmt.pix_mp.width = W; f.fmt.pix_mp.height = H;
    f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV21; f.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (ioctl(vfd, VIDIOC_S_FMT, &f) < 0) { logf_("S_FMT: %s", strerror(errno)); return -1; }
    // V4L2 drivers may silently adjust the request; we can't handle anything else.
    if ((int)f.fmt.pix_mp.width != W || (int)f.fmt.pix_mp.height != H || f.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV21) {
        logf_("camera gave %ux%u, wanted %dx%d NV21", f.fmt.pix_mp.width, f.fmt.pix_mp.height, W, H);
        return -1;
    }
    ystride = f.fmt.pix_mp.plane_fmt[0].bytesperline ? f.fmt.pix_mp.plane_fmt[0].bytesperline : (unsigned)W;
    // Driver quirk: this 4.9-era sunxi-vin returns num_planes = 0 from S_FMT for NV21.
    // The buffer really is one plane (Y followed by VU), so we always use one plane
    // (`.length = 1` below). QUERYBUF fails with EINVAL if you pass 0.
    struct v4l2_requestbuffers rb = {.count = NBUF, .type = BT, .memory = V4L2_MEMORY_MMAP};
    if (ioctl(vfd, VIDIOC_REQBUFS, &rb) < 0) { logf_("REQBUFS: %s", strerror(errno)); return -1; }
    nvbuf = rb.count > NBUF ? NBUF : rb.count;
    for (unsigned i = 0; i < nvbuf; i++) {
        struct v4l2_plane pl[VIDEO_MAX_PLANES] = {0};
        struct v4l2_buffer b = {.index = i, .type = BT, .memory = V4L2_MEMORY_MMAP, .length = 1, .m.planes = pl};
        if (ioctl(vfd, VIDIOC_QUERYBUF, &b) < 0) { logf_("QUERYBUF: %s", strerror(errno)); return -1; }
        vlen[i] = pl[0].length;
        vmem[i] = mmap(0, vlen[i], PROT_READ | PROT_WRITE, MAP_SHARED, vfd, pl[0].m.mem_offset);
        if (vmem[i] == MAP_FAILED) { vmem[i] = 0; logf_("mmap: %s", strerror(errno)); return -1; }
        if (ioctl(vfd, VIDIOC_QBUF, &b) < 0) { logf_("QBUF: %s", strerror(errno)); return -1; }
    }
    int t = BT;
    if (ioctl(vfd, VIDIOC_STREAMON, &t) < 0) { logf_("STREAMON: %s", strerror(errno)); return -1; }
    return 0;
}

static void cam_close(void) {
    if (vfd < 0) return;
    int t = BT;
    ioctl(vfd, VIDIOC_STREAMOFF, &t);
    for (unsigned i = 0; i < nvbuf; i++) if (vmem[i]) { munmap(vmem[i], vlen[i]); vmem[i] = 0; }
    struct v4l2_requestbuffers rb = {.count = 0, .type = BT, .memory = V4L2_MEMORY_MMAP};
    ioctl(vfd, VIDIOC_REQBUFS, &rb);  // free the driver's buffers before closing
    close(vfd);
    vfd = -1; nvbuf = 0;
}

// =============================================================================
// Encoder (CedarC)
// =============================================================================
//
// The call order follows libawrecorder and the CedarC encoder demo:
//   memops open -> VideoEncCreate -> SetParameter(...) -> VideoEncInit
//   -> GetParameter(SPS/PPS) -> AllocInputBuffer
// then, per frame:
//   GetOneAllocInputBuffer -> fill -> FlushCache -> AddOneInputBuffer
//   -> VideoEncodeOneFrame -> AlreadyUsed/ReturnOneAllocInputBuffer
//   -> GetOneBitstreamFrame/FreeOneBitStreamFrame

static VideoEncoder *enc;
static struct ScMemOpsS *memops;
// SPS+PPS (22 bytes on this encoder). The encoder does NOT repeat these in-band before
// keyframes, so we keep a copy and send it ahead of every keyframe ourselves.
static unsigned char hdr[256];
static size_t hdrlen;

static int enc_open(void) {
    memops = MemAdapterGetOpsS();
    if (!memops || memops->open() < 0) { logf_("MemAdapter open failed"); return -1; }
    enc = VideoEncCreate(VENC_CODEC_H264);
    if (!enc) { logf_("VideoEncCreate failed"); return -1; }
    VencH264Param p; memset(&p, 0, sizeof p);
    // Main profile, level 3.1, CABAC: the same as libawrecorder's stock settings.
    // Every browser decodes this, and level 3.1 covers 864x480@15 with room to spare.
    p.nProfile = 77; p.nLevel = 31; p.bEntropyCodingCABAC = 1;
    // QP range: stock uses [10, 40]. We allow up to 45 so the rate control can hold the
    // bitrate on fast-moving scenes (e.g. spinning in place) instead of overshooting.
    p.nMaxqp = 45; p.nMinqp = 10;
    p.nFramerate = FPS; p.nBitrate = BITRATE; p.nMaxKeyInterval = GOP;
    VideoEncSetParameter(enc, VENC_IndexParamH264Param, &p);
    // libawrecorder explicitly zeroes these three after setting the H.264 params; we
    // copy that rather than relying on the library's defaults.
    int zero = 0;
    VideoEncSetParameter(enc, VENC_IndexParamIfilter, &zero);
    VideoEncSetParameter(enc, VENC_IndexParamRotation, &zero);
    VideoEncSetParameter(enc, VENC_IndexParamSetPSkip, &zero);
    // Bitstream buffer: libawrecorder uses 2 MiB for widths up to 1919 and 4 MiB above.
    int vbv = 2 * 1024 * 1024;
    VideoEncSetParameter(enc, VENC_IndexParamSetVbvSize, &vbv);
    VencBaseConfig bc; memset(&bc, 0, sizeof bc);
    bc.nInputWidth = bc.nDstWidth = W;
    bc.nInputHeight = bc.nDstHeight = H;
    bc.nStride = (W + 15) & ~15;  // the encoder works in 16x16 macroblocks
    bc.eInputFormat = VENC_PIXEL_YVU420SP;
    bc.memops = memops;
    if (VideoEncInit(enc, &bc) != 0) { logf_("VideoEncInit failed"); return -1; }
    VencHeaderData hd = {0};
    if (VideoEncGetParameter(enc, VENC_IndexParamH264SPSPPS, &hd) != 0 || !hd.pBuffer || hd.nLength > sizeof hdr) {
        logf_("could not get SPS/PPS"); return -1;
    }
    memcpy(hdr, hd.pBuffer, hd.nLength); hdrlen = hd.nLength;
    // Input buffers are physically contiguous (DMA) memory owned by the encoder. We copy
    // each camera frame into one instead of handing the V4L2 buffer over directly. That
    // costs about 620 KB of memcpy per frame (about 9 MB/s, negligible), and avoids
    // depending on how the vin driver exposes physical addresses.
    // 4 buffers: we encode synchronously, so only one is in use at a time; extras are slack.
    unsigned ah = (H + 15) & ~15;
    VencAllocateBufferParam ab = {.nBufferNum = 4, .nSizeY = bc.nStride * ah, .nSizeC = bc.nStride * ah / 2};
    if (AllocInputBuffer(enc, &ab) != 0) { logf_("AllocInputBuffer failed"); return -1; }
    return 0;
}

static void enc_close(void) {
    if (enc) { VideoEncDestroy(enc); enc = 0; }
    if (memops) { memops->close(); memops = 0; }
}

static void stop_pipeline(void) { cam_close(); enc_close(); logf_("camera stopped"); }

static int start_pipeline(void) {
    if (enc_open() < 0 || cam_open() < 0) { stop_pipeline(); return -1; }
    // A fresh encoder starts with a keyframe, but make sure no client gets the first
    // frames without SPS/PPS (e.g. after a restart while clients stayed connected).
    for (int i = 0; i < ncl; i++) cl[i].need_key = 1;
    logf_("camera started %dx%d@%d, %d bps, SPS/PPS %zu bytes", W, H, FPS, BITRATE, hdrlen);
    return 0;
}

// Encode one captured NV21 frame and fan it out to clients.
static int encode_frame(const unsigned char *src, long long pts) {
    VencInputBuffer in; memset(&in, 0, sizeof in);
    if (GetOneAllocInputBuffer(enc, &in) < 0) { logf_("no free input buffer"); return 0; }
    // Copy row by row, because the camera stride and encoder stride could differ in
    // general (both are 864 at the default size). NV21 = H rows of Y, then H/2 rows of
    // interleaved VU at the same stride.
    unsigned es = (W + 15) & ~15;
    const unsigned char *sy = src, *sc = src + (size_t)ystride * H;
    for (int r = 0; r < H; r++) memcpy(in.pAddrVirY + (size_t)r * es, sy + (size_t)r * ystride, W);
    for (int r = 0; r < H / 2; r++) memcpy(in.pAddrVirC + (size_t)r * es, sc + (size_t)r * ystride, W);
    in.nPts = pts;
    // Write the CPU cache back to RAM so the encoder hardware sees our writes.
    FlushCacheAllocInputBuffer(enc, &in);
    if (AddOneInputBuffer(enc, &in) < 0) { ReturnOneAllocInputBuffer(enc, &in); return 0; }
    int rc = VideoEncodeOneFrame(enc);  // blocks for a few ms while the hardware runs
    AlreadyUsedInputBuffer(enc, &in);
    ReturnOneAllocInputBuffer(enc, &in);
    if (rc != 0) { logf_("VideoEncodeOneFrame: %d", rc); return 0; }
    VencOutputBuffer out; memset(&out, 0, sizeof out);
    // Normally exactly one output frame per input frame; loop to drain just in case.
    while (GetOneBitstreamFrame(enc, &out) == 0) {
        send_frame(hdr, hdrlen, out.pData0, out.nSize0, out.pData1, out.nSize1, out.nFlag & VENC_BUFFERFLAG_KEYFRAME);
        FreeOneBitStreamFrame(enc, &out);
        memset(&out, 0, sizeof out);
    }
    return 0;
}

static void on_signal(int s) { (void)s; quit = 1; }

// =============================================================================
// Main loop
// =============================================================================
//
// Single-threaded: one poll() over the listening socket, the camera fd (while
// running) and all clients. The camera and encoder are only open while at least one
// client is connected, so the sensor stays powered off otherwise, the same as the old
// video_monitor setup.

int main(int argc, char **argv) {
    int o;
    while ((o = getopt(argc, argv, "d:p:W:H:f:b:g:")) != -1) switch (o) {
        case 'd': dev = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 'W': W = atoi(optarg); break;
        case 'H': H = atoi(optarg); break;
        case 'f': FPS = atoi(optarg); break;
        case 'b': BITRATE = atoi(optarg); break;
        case 'g': GOP = atoi(optarg); break;
        default: fprintf(stderr, "usage: %s [-d dev] [-p port] [-W w] [-H h] [-f fps] [-b bps] [-g gop]\n", argv[0]); return 2;
    }
    signal(SIGPIPE, SIG_IGN);  // a disconnected client must not kill us
    // SIGINT/SIGTERM exit the loop cleanly, so the camera and encoder get released.
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, 0); sigaction(SIGTERM, &sa, 0);

    int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);  // allow quick restarts
    // Listens on all interfaces, like the old setup; the firewall in _root_postboot.sh
    // keeps it off the LAN (only 1984/8555 are allowed from Tailscale).
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(ls, (void *)&a, sizeof a) < 0 || listen(ls, 4) < 0) { logf_("listen :%d: %s", port, strerror(errno)); return 1; }
    logf_("listening on :%d (%s)", port, dev);

    int running = 0, fails = 0;
    while (!quit) {
        struct pollfd pf[2 + MAXC]; int n = 0;
        pf[n++] = (struct pollfd){.fd = ls, .events = POLLIN};
        int cam_idx = -1;
        if (running) { cam_idx = n; pf[n++] = (struct pollfd){.fd = vfd, .events = POLLIN}; }
        int cbase = n;
        for (int i = 0; i < ncl; i++) pf[n++] = (struct pollfd){.fd = cl[i].fd, .events = POLLIN};
        // While streaming, a new frame arrives every ~67 ms (15 fps). Waiting 2 s with
        // nothing from the camera means it has stalled, so we restart the pipeline.
        // When idle we sleep until a client connects.
        int pr = poll(pf, n, running ? 2000 : -1);
        if (pr < 0) { if (errno == EINTR) continue; break; }

        // Clients never send us anything, so a readable socket means it was closed
        // (recv returns 0) or errored. Any stray bytes are just discarded.
        for (int i = ncl - 1; i >= 0; i--) {
            if (!(pf[cbase + i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[256]; ssize_t r = recv(cl[i].fd, buf, sizeof buf, MSG_DONTWAIT);
            if (r <= 0) drop_client(i, "closed");
        }
        if (pf[0].revents & POLLIN) {
            int c = accept4(ls, 0, 0, SOCK_CLOEXEC);
            if (c >= 0 && ncl < MAXC) {
                // 1 MiB send buffer absorbs short network hiccups (see send_frame);
                // TCP_NODELAY sends each frame immediately for low latency when driving.
                int sb = 1 << 20;
                setsockopt(c, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);
                setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                cl[ncl].fd = c; cl[ncl].need_key = 1; ncl++;
                logf_("client %d connected (%d total)", c, ncl);
            } else if (c >= 0) close(c);
        }
        // First client arrived: power up. If the camera or encoder won't start (e.g.
        // someone else has /dev/video0 open), disconnect the clients and let them
        // retry; after 5 consecutive failures, exit instead of looping forever.
        if (ncl && !running) {
            if (start_pipeline() == 0) { running = 1; fails = 0; }
            else {
                if (++fails >= 5) { logf_("giving up after %d failures", fails); return 1; }
                while (ncl) drop_client(ncl - 1, "camera failed to start");
                sleep(1);
            }
            continue;
        }
        // Last client gone: power down.
        if (!ncl && running) { stop_pipeline(); running = 0; continue; }
        if (!running) continue;
        // Only a real poll timeout (pr == 0) counts as a camera stall. Waking up for a
        // client event while the camera has no frame yet is normal.
        if (pr == 0) { logf_("camera timeout, restarting"); stop_pipeline(); running = 0; continue; }
        if (pf[cam_idx].revents & (POLLERR | POLLHUP)) { logf_("camera error, restarting"); stop_pipeline(); running = 0; continue; }
        if (!(pf[cam_idx].revents & POLLIN)) continue;
        struct v4l2_plane pl[VIDEO_MAX_PLANES] = {0};
        struct v4l2_buffer b = {.type = BT, .memory = V4L2_MEMORY_MMAP, .length = 1, .m.planes = pl};
        if (ioctl(vfd, VIDIOC_DQBUF, &b) < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            logf_("DQBUF: %s, restarting", strerror(errno)); stop_pipeline(); running = 0; continue;
        }
        // Encode synchronously, then give the buffer straight back to the driver. The
        // hardware encoder takes a few ms per frame, well within the 67 ms budget.
        encode_frame(vmem[b.index], (long long)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec);
        ioctl(vfd, VIDIOC_QBUF, &b);
    }
    if (running) stop_pipeline();
    while (ncl) drop_client(ncl - 1, "shutdown");
    close(ls);
    logf_("exit");
    return 0;
}
