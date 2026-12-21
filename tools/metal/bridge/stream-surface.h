// WINMAC_STREAM_SURFACE: the pair of shared IOSurfaces the bridge draws the
// title's picture into, and the header file the stream host reads to find
// the latest complete frame. Included once from tools/macos/metal-bridge.sh
// before stream-made-frame.h.

// WINMAC_STREAM_SURFACE=<file>: the title's picture (its output plane, at the
// plane's own size) is drawn into a pair of shared IOSurfaces; the header file
// names the surface that holds the latest complete frame and counts frames.
// The stream host looks that surface up by its ID and encodes it: raw game
// output, no window and no screen capture.
struct stream_header {
    uint32_t magic, version, id, width, height, pixel_format;
    uint64_t frame;
};
static int stream_on = -1;
static struct stream_header *stream_hdr;
static IOSurfaceRef stream_surface[2];
static id<MTLTexture> stream_tex[2];
static int stream_next;
static int stream_hdr_fmt = -1;

// The surface's pixel format: BGRA8, or 10-bit RGB ('l10r', ARGB2101010LEPacked) with HDR10 output
// (hdr.h) so the stream carries the title's PQ picture, matching the BGR10A2Unorm drawable.
static uint32_t stream_pixel_format(void)
{
    return hdr_on() ? 0x6c313072u : 0x42475241u;
}

static int stream_enabled(void)
{
    if (stream_on < 0) {
        stream_on = 0;
        const char *path = getenv("WINMAC_STREAM_SURFACE");
        if (path && *path) {
            int fd = open(path, O_RDWR | O_CREAT, 0600);
            if (fd >= 0 && ftruncate(fd, 4096) == 0) {
                void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    stream_hdr = m;
                    stream_hdr->magic = 0x4d525453;   // "STRM"
                    stream_hdr->version = 1;
                    stream_on = 1;
                }
            }
            if (fd >= 0) close(fd);
        }
    }
    return stream_on;
}

// The texture the next frame goes to. Both surfaces are made again when the
// picture's size changes.
static id<MTLTexture> stream_target(NSUInteger width, NSUInteger height)
{
    int hdr = hdr_on();
    if (stream_tex[0] && (stream_tex[0].width != width || stream_tex[0].height != height || stream_hdr_fmt != hdr)) {
        stream_tex[0] = nil;
        stream_tex[1] = nil;
        for (int i = 0; i < 2; i++) {
            if (stream_surface[i]) { CFRelease(stream_surface[i]); stream_surface[i] = NULL; }
        }
    }
    if (!stream_tex[0]) {
        stream_hdr_fmt = hdr;
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @(width),
            (id)kIOSurfaceHeight: @(height),
            (id)kIOSurfaceBytesPerElement: @(4),
            (id)kIOSurfacePixelFormat: @(stream_pixel_format()),
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            // Named in the registry so the stream host can look it up by ID.
            (id)kIOSurfaceIsGlobal: @YES,
#pragma clang diagnostic pop
        };
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:hdr ? MTLPixelFormatBGR10A2Unorm : MTLPixelFormatBGRA8Unorm
                                                                                      width:width height:height mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        for (int i = 0; i < 2; i++) {
            stream_surface[i] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            stream_tex[i] = stream_surface[i] ? [device newTextureWithDescriptor:td iosurface:stream_surface[i] plane:0] : nil;
            if (!stream_tex[i]) {
                fprintf(stderr, "winmac_metal: stream surface unavailable (%lux%lu)\n",
                        (unsigned long)width, (unsigned long)height);
                for (int j = i; j >= 0; j--) {
                    stream_tex[j] = nil;
                    if (stream_surface[j]) { CFRelease(stream_surface[j]); stream_surface[j] = NULL; }
                }
                return nil;
            }
        }
        stream_next = 0;
    }
    return stream_tex[stream_next];
}
