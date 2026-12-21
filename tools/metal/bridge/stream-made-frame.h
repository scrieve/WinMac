// WINMAC_STREAM_SURFACE with frame generation: the made frame between two drawn
// ones goes into the stream surface too, so the stream carries the rate shown
// (both drawn and made frames), not only the drawn ones. Included once, after
// stream_target() in tools/macos/metal-bridge.sh.

// The host polls the header every 2 ms, and a made frame and the drawn frame
// after it are published together (their command buffers complete back to
// back), so a single (id, frame) pair in the header can hide one of them.
// Published frames also go into a ring in the header: bytes 32..35 carry the
// count of frames published (u32), from byte 64 sixteen entries of 16 bytes:
// {u32 surface id, u32 zero, u64 frame number}. The reader walks forward from
// the count it last saw.
struct stream_ring_entry {
  uint32_t id, pad;
  uint64_t frame;
};
static os_unfair_lock stream_ring_lock = OS_UNFAIR_LOCK_INIT;

static void stream_ring_put(uint32_t id, uint64_t frame) {
  if (!stream_hdr)
    return;
  os_unfair_lock_lock(&stream_ring_lock);
  uint32_t n = *(uint32_t *)((char *)stream_hdr + 32);
  struct stream_ring_entry *e =
      &((struct stream_ring_entry *)((char *)stream_hdr + 64))[n & 15];
  e->id = id;
  e->frame = frame;
  __atomic_store_n((uint32_t *)((char *)stream_hdr + 32), n + 1,
                   __ATOMIC_RELEASE);
  stream_hdr->id = id;
  __atomic_store_n(&stream_hdr->frame, frame, __ATOMIC_RELEASE);
  os_unfair_lock_unlock(&stream_ring_lock);
}

// Records stream surface `slot` as the latest complete frame; called from a
// command buffer's completion handler.
static void stream_publish(int slot, uint64_t frame_seq, uint32_t w, uint32_t h) {
  if (!stream_hdr)
    return;
  IOSurfaceRef surface = stream_surface[slot & 1];
  if (!surface)
    return;
  stream_hdr->width = w;
  stream_hdr->height = h;
  stream_hdr->pixel_format = stream_pixel_format();
  stream_ring_put(IOSurfaceGetID(surface), frame_seq);
}

// Encodes the copy of `tex` into the next stream surface on a Metal 3 `cb` and
// returns its slot, -1 when there is nothing to copy. `overlay` is drawn over
// the picture, `fence` is waited for first.
static int stream_copy(id<MTLCommandBuffer> cb, id<MTLTexture> tex,
                       id<MTLRenderPipelineState> pipeline,
                       id<MTLTexture> overlay,
                       id<MTLRenderPipelineState> overlay_pipeline,
                       id<MTLFence> fence) {
  if (!cb || !tex || !pipeline || !stream_enabled())
    return -1;
  id<MTLTexture> dst = stream_target(tex.width, tex.height);
  if (!dst)
    return -1;
  MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
  pass.colorAttachments[0].texture = dst;
  pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
  [enc setViewport:(MTLViewport){0, 0, (double)tex.width, (double)tex.height, 0, 1}];
  if (fence)
    [enc waitForFence:fence beforeStages:MTLRenderStageFragment];
  [enc setRenderPipelineState:pipeline];
  [enc setFragmentTexture:tex atIndex:0];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  if (overlay && overlay_pipeline) {
    [enc setRenderPipelineState:overlay_pipeline];
    [enc setFragmentTexture:overlay atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  }
  [enc endEncoding];
  int slot = stream_next;
  stream_next ^= 1;
  return slot;
}

// Publishes `slot` as frame `frame_seq` when `cb` completes.
static void stream_copy_done(id<MTLCommandBuffer> cb, int slot, uint32_t w,
                             uint32_t h, u64 frame_seq) {
  if (slot < 0)
    return;
  [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
    if (done.status == MTLCommandBufferStatusCompleted)
      stream_publish(slot, frame_seq, w, h);
  }];
}

// A made frame: drawn frames are numbered 2n+1 and made frames 2n, so both
// move the reader on and never repeat.
static void stream_publish_made(id<MTLTexture> tex, id<MTLCommandBuffer> cb,
                                id<MTLRenderPipelineState> pipeline,
                                u64 frame_seq) {
  int slot = stream_copy(cb, tex, pipeline, nil, nil, nil);
  stream_copy_done(cb, slot, (uint32_t)tex.width, (uint32_t)tex.height, frame_seq);
}
