#define CA_PRIVATE_IMPLEMENTATION
#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#define MTK_PRIVATE_IMPLEMENTATION

#include <chrono>
#include <iostream>
#include <memory>
#include <vector>

#include <execinfo.h>
#include <signal.h>
#include <simd/simd.h>

#include <Metal/Metal.hpp>
#include <AppKit/AppKit.hpp>
#include <MetalKit/MetalKit.hpp>

#include "mouse_click_bridge.h"

//
// @Note(impcuong): Abbrev-list
//   + mtl  := Metal
//   + NS   := NeXTSTEP
//   + CG   := CoreGraphic
//   + res  := resource
//   + enc  := encode
//   + txt  := texture
//   + desc := descriptor
//

const char *mtl_shader = R"(
#include <metal_stdlib>

using namespace metal;

kernel void add_same_sz_arr_pair(
    device const float *f [[buffer(0)]],
    device const float *s [[buffer(1)]],
    device float *r [[buffer(2)]],
    uint id [[thread_position_in_grid]])
{
  r[id] = f[id] + s[id];
}

struct Visible_Vert
{
  float4 pos [[position]];
  float4 rgba;
  float2 coord;
};

vertex Visible_Vert draw_vert_window(uint vert_id [[vertex_id]])
{
  constexpr float2 pos[6] = {
    float2(-1, -1), float2(1, -1), float2(-1, 1),
    float2(-1, 1),  float2(1, -1), float2(1, 1),
  };
  constexpr float2 coords[6] = {
    float2(0, 1), float2(1, 1), float2(0, 0),
    float2(0, 0), float2(1, 1), float2(1, 0),
  };

  Visible_Vert vert;
  vert.pos = float4(pos[vert_id], 0, 1);
  vert.coord = coords[vert_id];
  return vert;
}

fragment float4 draw_frag_window(Visible_Vert in [[stage_in]],
    texture2d<float> txt [[texture(0)]])
{
  constexpr sampler screen_obj(address::clamp_to_edge, filter::linear);
  return txt.sample(screen_obj, in.coord);
}

struct Vert
{
  float4 pos;
  float4 rgba;
};

vertex Visible_Vert draw_vert_triangle(uint vert_id [[vertex_id]],
    uint instance_id [[instance_id]],
    constant float2 *offsets [[buffer(0)]],
    constant Vert *verts [[buffer(1)]])
{
  Visible_Vert triangle;
  triangle.pos = verts[vert_id].pos + float4(offsets[instance_id], 0.0, 0.0);
  triangle.rgba = verts[vert_id].rgba; // ???

  return triangle;
}

fragment float4 draw_frag_triangle()
{
  return float4(1.0f, 0.2f, 0.1f, 1.0f); // Opaque red-orange
}

vertex Visible_Vert draw_vert_triangle_outline(uint vert_id [[vertex_id]],
    uint instance_id [[instance_id]],
    constant float2 *offsets [[buffer(0)]],
    constant Vert *verts [[buffer(1)]])
{
  constexpr float _margin = 0.05f;
  // Visit order to close the outline of a triangle: 0->1->2->0.
  uint id = (vert_id == 3) ? 0 : vert_id;
  float4 pos = verts[id].pos;
  // Expand non-zero coords away from the origin.
  if (pos.x != 0.0f)
    pos.x += sign(pos.x) * _margin;
  if (pos.y != 0.0f)
    pos.y += sign(pos.y) * _margin;

  Visible_Vert triangle_outline;
  triangle_outline.pos = pos + float4(offsets[instance_id], 0.0f, /*depth=*/ -0.25f);

  return triangle_outline;
}

fragment float4 draw_frag_triangle_outline()
{
  return float4(0.0f, 0.0f, 0.0f, 1.0f); // Black
}

vertex Visible_Vert draw_vert_triangle_shadow(uint vert_id [[vertex_id]],
    uint instance_id [[instance_id]],
    constant float2 *offsets [[buffer(0)]],
    constant Vert *verts [[buffer(1)]])
{
  constexpr float2 _shadow_shift = float2(0.025f, -0.035f);
  Visible_Vert triangle_shadow;
  triangle_shadow.pos = verts[vert_id].pos
    + float4(offsets[instance_id] + _shadow_shift, 0.0f, 0.0f);
  triangle_shadow.rgba = float4(0.1f, 0.1f, 0.1f, 1.0f);

  return triangle_shadow;
}

fragment float4 draw_frag_triangle_shadow(Visible_Vert shadow_vert [[stage_in]])
{
  return shadow_vert.rgba;
}
)";

struct Mtl_Release
{
  template<typename T>
  void operator()(T *uniq_ptr)
  {
    if (uniq_ptr)
      uniq_ptr->release();
  }
};
using Render_PState_Ptr = std::unique_ptr<MTL::RenderPipelineState, Mtl_Release>;

struct Circle_Motion
{
  float center_x = 0.0f;
  float center_y = 0.0f;
  float radius = 0.3f;
  float angular_speed = 1.5f;
  float angle = 0.0f;

  void update_delta(float delta_sec)
  {
    angle += angular_speed * delta_sec;
  }

  void update_circle_pos(float &x, float &y) const
  {
    x = center_x + radius * std::cos(angle);
    y = center_y + radius * std::sin(angle);
  }
};

struct Vert
{
  simd::float4 pos;
  simd::float4 rgba;
};

class Renderer : public MTK::ViewDelegate
{
public:
  MTL::Device *device;
  MTL::CommandQueue *queue;
  std::vector<Render_PState_Ptr> &pstates;
  MTL::Texture *texture;

  Circle_Motion circle_motion;
  std::chrono::steady_clock::time_point last_frame = std::chrono::steady_clock::now();

  Renderer(MTL::Device *dev, MTL::CommandQueue *queue, std::vector<Render_PState_Ptr> &pstates, MTL::Texture *txt)
    : device(dev), queue(queue), pstates(pstates), texture(txt) {}

  void set_pos_follow_mouse_click(float x, float y)
  {
    this->x_ = x;
    this->y_ = y;
    this->circle_motion.center_x = x;
    this->circle_motion.center_y = y;
  }

  void drawInMTKView(MTK::View *view) override
  {
    MTL::RenderPassDescriptor *rpd = view->currentRenderPassDescriptor();
    if (!rpd)
      return;

    CA::MetalDrawable *drawable = view->currentDrawable();
    if (!drawable)
      return;

    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - last_frame).count();
    // Avoid a large jump if rendering pauses or the window is dragged
    if (dt > 0.05f)
      dt = 0.05f;
    last_frame = now;

    MTL::CommandBuffer *cmd = queue->commandBuffer();
    MTL::RenderCommandEncoder *enc = cmd->renderCommandEncoder(rpd);

    enc->setRenderPipelineState(pstates[0].get());
    enc->setFragmentTexture(texture, 0 /*index=*/);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle,
        NS::UInteger(0) /*vertexStart=*/, NS::UInteger(6) /*vertexCount=*/);

    circle_motion.update_delta(dt);
    circle_motion.update_circle_pos(this->x_, this->y_);

    constexpr float _spacing = 0.25f;
#define _triangle_quan 5
    const float offsets[_triangle_quan][2] = {
      {this->x_ - _spacing, this->y_ - _spacing},
      {this->x_ - _spacing, this->y_ + _spacing},
      {this->x_, this->y_},
      {this->x_ + _spacing, this->y_ - _spacing},
      {this->x_ + _spacing, this->y_ + _spacing},
    };
    MTL::Buffer *offsets_buf = device->newBuffer(
        /*pointer=*/ offsets,
        /*length=*/ sizeof(offsets),
        /*options=*/ MTL::ResourceStorageModeShared);

    constexpr float _coord = 0.15f;
    const Vert verts[3] = {
      {{0.0f, _coord, 0.0f, 1.0f}, {1, 0, 0, 1}},
      {{-_coord, -_coord, 0.0f, 1.0f}, {0, 1, 0, 1}},
      {{_coord, -_coord, 0.0f, 1.0f}, {0, 0, 1, 1}},
    };
    MTL::Buffer *verts_buf = device->newBuffer(
        /*pointer=*/ verts,
        /*length=*/ sizeof(verts),
        /*options=*/ MTL::ResourceStorageModeShared);

    // Shadow-drawed for all `_triangle_quan` triangles.
    enc->setRenderPipelineState(pstates[3].get());
    enc->setVertexBuffer(offsets_buf, /*offset=*/ 0, /*index=*/ 0);
    enc->setVertexBuffer(verts_buf, /*offset=*/ 0, /*index=*/ 1);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle,
        /*vertexStart=*/ NS::UInteger(0),
        /*vertexCount=*/ NS::UInteger(3),
        /*instanceCount=*/ NS::UInteger(_triangle_quan));

    // Color-filled for all `_triangle_quan` triangles.
    enc->setRenderPipelineState(pstates[1].get());
    // enc->setVertexBytes(offset, sizeof(offset) /*length=*/, 0 /*index=*/);
    enc->setVertexBuffer(offsets_buf, /*offset=*/ 0, /*index=*/ 0);
    enc->setVertexBuffer(verts_buf, /*offset=*/ 0, /*index=*/ 1);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle,
        /*vertexStart=*/ NS::UInteger(0),
        /*vertexCount=*/ NS::UInteger(3),
        /*instanceCount=*/ NS::UInteger(_triangle_quan));

    // Outline-drawed for all `_triangle_quan` triangles.
    enc->setRenderPipelineState(pstates[2].get());
    enc->setVertexBuffer(offsets_buf, /*offset=*/ 0, /*index=*/ 0);
    enc->setVertexBuffer(verts_buf, /*offset=*/ 0, /*index=*/ 1);
    enc->drawPrimitives(MTL::PrimitiveTypeLineStrip,
        /*vertexStart=*/ NS::UInteger(0),
        /*vertexCount=*/ NS::UInteger(4),
        /*instanceCount=*/ NS::UInteger(_triangle_quan));

    enc->endEncoding();
    cmd->presentDrawable(drawable);
    cmd->commit();
  }

  void drawableSizeWillChange(MTK::View *view, CGSize size) override {}

private:
  float x_ = 0.0f;
  float y_ = 0.0f;
};

static void move_fg_obj_by_mouse_click(float x, float y, void *ctx)
{
  printf("Click pos := (%f, %f)\n", x, y);
  static_cast<Renderer *>(ctx)->set_pos_follow_mouse_click(x, y);
}

void capture_signal_then_report(int sig_no, siginfo_t *info, void *_ctx)
{
  fprintf(stderr, "INFO: Emitted signal: %d\n", sig_no);
  fprintf(stderr, "INFO: Violated address (si_addr): %p\n", info->si_addr);

  const int _depth = 20;
  void *report[_depth];
  size_t size = backtrace(report, _depth);
  fprintf(stderr, "INFO: Stack-trace:\n");
  // Using the literal '2' for STDERR_FILENO since you noted the constant issue.
  backtrace_symbols_fd(report, size, 2 /*fd=*/);

  signal(sig_no, SIG_DFL);
  raise(sig_no);
}

const float _W = 1024.0;
const float _H = 1024.0;

int main()
{
#define ENABLE_STACKTRACE
#ifdef ENABLE_STACKTRACE
  struct sigaction sig_reporter = {0};
  // union __sigaction_u
  // {
  //   void (*__sa_handler)(int);
  //   void (*__sa_sigaction)(int, siginfo_t *, void *);
  // };
  // #define sa_sigaction __sigaction_u.__sa_sigaction
  sig_reporter.sa_sigaction = capture_signal_then_report;
  sigemptyset(&sig_reporter.sa_mask);
  sig_reporter.sa_flags = SA_SIGINFO;

  if (sigaction(SIGSEGV, &sig_reporter, NULL) == -1)
    perror("ERROR: Segmentation fault has been found!");
#endif

  // ----- //

  NS::AutoreleasePool *res_pool = NS::AutoreleasePool::alloc()->init();

  NS::SharedPtr<MTL::Device> mtl_dev = NS::TransferPtr(MTL::CreateSystemDefaultDevice());
  NS::UInteger alloc_sz = mtl_dev.get()->currentAllocatedSize();
  std::cout << "alloc_sz = " << alloc_sz << "\n";
  MTL::CommandQueue *mtl_cmd_queue = mtl_dev.get()->newCommandQueue();

  // ----- //

  using MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB;

  NS::Error *mtl_err = nullptr;
  NS::String *lib_name = NS::String::string(mtl_shader, NS::UTF8StringEncoding);
  MTL::Library *mtl_lib = mtl_dev->newLibrary(lib_name, nullptr /*options=*/, &mtl_err);
  if (!mtl_lib)
  {
    std::cerr << "Metal library compilation failed: "
              << (mtl_err ? mtl_err->localizedDescription()->utf8String()
                          : "unknown error")
              << '\n';
    return 1;
  }

  // ---

  NS::String *compute_func_name = NS::String::string("add_same_sz_arr_pair", NS::UTF8StringEncoding);
  MTL::Function *mtl_compute_func = mtl_lib->newFunction(compute_func_name);
  MTL::ComputePipelineState *mtl_compute_pstate = mtl_dev->newComputePipelineState(mtl_compute_func, &mtl_err);
  if (mtl_err)
  {
    std::cerr << mtl_err->localizedFailureReason()->utf8String() << "\n";
    return 1;
  }

  // ---

  std::vector<Render_PState_Ptr> mtl_render_pstates;
  auto init_render_pstate_with = [&](MTL::Function *vert_func, MTL::Function *frag_func) -> bool
  {
    auto *render_pdesc = MTL::RenderPipelineDescriptor::alloc()->init();
    render_pdesc->setVertexFunction(vert_func);
    render_pdesc->setFragmentFunction(frag_func);
    render_pdesc->colorAttachments()->object(0 /*attachmentIndex=*/)->setPixelFormat(PixelFormatBGRA8Unorm_sRGB);

    auto *render_pstate = mtl_dev->newRenderPipelineState(render_pdesc, &mtl_err);
    if (!render_pstate)
    {
      auto err_msg = mtl_err
        ? mtl_err->localizedFailureReason()->utf8String()
        : "Could not create this render-pipeline";
      std::cerr << err_msg << '\n';
      return false;
    }

    mtl_render_pstates.emplace_back(render_pstate);
    return true;
  };

  // --- Background ---

  NS::String *draw_vert_window_func_name = NS::String::string("draw_vert_window", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_vert_window_func = mtl_lib->newFunction(draw_vert_window_func_name);

  NS::String *draw_frag_window_func_name = NS::String::string("draw_frag_window", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_frag_window_func = mtl_lib->newFunction(draw_frag_window_func_name);

  if (!init_render_pstate_with(mtl_draw_vert_window_func, mtl_draw_frag_window_func))
      return 1;

  // --- Foreground ---

  NS::String *draw_vert_triangle_func_name = NS::String::string("draw_vert_triangle", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_vert_triangle_func = mtl_lib->newFunction(draw_vert_triangle_func_name);

  NS::String *draw_frag_triangle_func_name = NS::String::string("draw_frag_triangle", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_frag_triangle_func = mtl_lib->newFunction(draw_frag_triangle_func_name);

  if (!init_render_pstate_with(mtl_draw_vert_triangle_func, mtl_draw_frag_triangle_func))
    return 1;

  NS::String *draw_vert_triangle_outline_func_name = NS::String::string("draw_vert_triangle_outline", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_vert_triangle_outline_func = mtl_lib->newFunction(draw_vert_triangle_outline_func_name);

  NS::String *draw_frag_triangle_outline_func_name = NS::String::string("draw_frag_triangle_outline", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_frag_triangle_outline_func = mtl_lib->newFunction(draw_frag_triangle_outline_func_name);

  if (!init_render_pstate_with(mtl_draw_vert_triangle_outline_func, mtl_draw_frag_triangle_outline_func))
    return 1;

  NS::String *draw_vert_triangle_shadow_func_name = NS::String::string("draw_vert_triangle_shadow", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_vert_triangle_shadow_func = mtl_lib->newFunction(draw_vert_triangle_shadow_func_name);

  NS::String *draw_frag_triangle_shadow_func_name = NS::String::string("draw_frag_triangle_shadow", NS::UTF8StringEncoding);
  MTL::Function *mtl_draw_frag_triangle_shadow_func = mtl_lib->newFunction(draw_frag_triangle_shadow_func_name);

  if (!init_render_pstate_with(mtl_draw_vert_triangle_shadow_func, mtl_draw_frag_triangle_shadow_func))
    return 1;

  // ----- //

  const size_t arr_sz = static_cast<size_t>(_W * _H);
  const float real_sz = sizeof(float) * arr_sz;

  MTL::Buffer *buf_f = mtl_dev->newBuffer(real_sz, MTL::ResourceStorageModeShared);
  MTL::Buffer *buf_s = mtl_dev->newBuffer(real_sz, MTL::ResourceStorageModeShared);
  MTL::Buffer *buf_r = mtl_dev->newBuffer(real_sz, MTL::ResourceStorageModeShared);

  float *f = static_cast<float *>(buf_f->contents()); // typeof(buf_f->contents()) := <void *>
  float *s = static_cast<float *>(buf_s->contents()); // typeof(buf_s->contents()) := <void *>
  for (int i = 0; i < arr_sz; i++)
  {
    f[i] = 2;
    s[i] = i;
  }

  // ----- //

  MTL::CommandBuffer *mtl_cmd_buf = mtl_cmd_queue->commandBuffer();
  MTL::ComputeCommandEncoder *mtl_cmd_enc = mtl_cmd_buf->computeCommandEncoder();
  mtl_cmd_enc->setComputePipelineState(mtl_compute_pstate);
  mtl_cmd_enc->setBuffer(buf_f, 0 /*offset=*/, 0 /*index=*/);
  mtl_cmd_enc->setBuffer(buf_s, 0 /*offset=*/, 1 /*index=*/);
  mtl_cmd_enc->setBuffer(buf_r, 0 /*offset=*/, 2 /*index=*/);
  mtl_cmd_enc->dispatchThreads(MTL::Size::Make(arr_sz /*width=*/, 1 /*height=*/, 1 /*depth=*/) /*threadsPerGrid=*/,
      MTL::Size::Make(mtl_compute_pstate->maxTotalThreadsPerThreadgroup(), 1, 1) /*threadsPerThreadgroup=*/);
  mtl_cmd_enc->endEncoding();

  mtl_cmd_buf->commit();
  mtl_cmd_buf->waitUntilCompleted();

  // ----- //

  auto res = static_cast<float *>(std::malloc(real_sz));
  std::memcpy(res, buf_r->contents(), real_sz);
  // auto res = static_cast<float *>(buf_r->contents());
  for (int i = 0; i < arr_sz / 1000; i++)
  {
    std::cout << "f: " << f[i] << ", s: " << s[i] << " | ";
    std::cout << f[i] << " + " << s[i] << " = " << res[i] << "\n";
  }

  buf_f->release();
  buf_s->release();
  // @Note: Uncomment this one will collapse the whole render-pipeline.
  //    Which can be rationalized as SEGV error in term of read-access violation.
  // @Hack: Get rid of the abundance `buf_r` object by uplifting the
  //    manual memory allocation, an old-schooled mechanism.
  buf_r->release();

  mtl_compute_pstate->release();
  mtl_compute_func->release();

  // ------ //

  //
  // Creates texture to display the precomputed data.
  //

  MTL::TextureDescriptor *mtl_txt_desc = MTL::TextureDescriptor::alloc()->init();
  mtl_txt_desc->setWidth(_W);
  mtl_txt_desc->setHeight(_H);
  mtl_txt_desc->setPixelFormat(PixelFormatBGRA8Unorm_sRGB);
  mtl_txt_desc->setUsage(MTL::TextureUsageShaderRead);

  MTL::Texture *mtl_txt = mtl_dev->newTexture(mtl_txt_desc /*descriptor=*/);

  //
  // Converts our float-array to RGBA pixels
  //

  float min_val = *std::min_element(res, res + arr_sz);
  float max_val = *std::max_element(res, res + arr_sz);

  std::vector<uint8_t> pixels(arr_sz * 4);
  for (int i = 0; i < arr_sz; i++)
  {
    float norm = (res[i] - min_val) / (max_val - min_val);
    // @Note: Normalize to 0-255 range.
    uint8_t color = static_cast<uint8_t>(norm * 255.0f);
    pixels[i * 4 + 0] = color; // R
    pixels[i * 4 + 1] = color; // G
    pixels[i * 4 + 2] = color; // B
    pixels[i * 4 + 3] = 255;   // A
  }

  //
  // Uploads to this texture.
  //

  MTL::Region mtl_region(0, 0, _W, _H);
  mtl_txt->replaceRegion(mtl_region, 0 /*level=*/, pixels.data() /*pixelBytes=*/, _W * 4 /*bytesPerRow=*/);

  // ----- //

  //
  // Setups phase.
  //

  // @Docs: https://en.wikipedia.org/wiki/NeXTSTEP
  NS::Application *app = NS::Application::sharedApplication();

  using NS::StringEncoding::UTF8StringEncoding;

  CGRect content_rect = {
    .origin = {.x = 100.0, .y = 100.0},
    .size = {.width = _W, .height = _H}
  };
  NS::Window *app_window = NS::Window::alloc()->init(
      content_rect,
      NS::WindowStyleMaskClosable | NS::WindowStyleMaskTitled /*styleMask=*/,
      NS::BackingStoreBuffered /*backing=*/,
      false /*defer=*/
  );

  assert(mtl_dev.get() != nullptr);
  // From: <Foundation/NSObject.hpp>
  // namespace NS
  // {
  //   template <class _Class, class _Base = class Object>
  //   class _NS_EXPORT Referencing : public _Base
  //   {
  //     public:
  //       _Class   *retain();
  //       void     release();
  //       _Class   *autorelease();
  //       UInteger retainCount() const;
  //   };
  // }
  //
  // From: <MetalKit/MTKView.hpp>
  // class View : public NS::Referencing<MTK::View, NS::View> { ... }
  MTK::View *app_view = MTK::View::alloc()->init(content_rect /*frame=*/, mtl_dev.get() /*pDevice=*/);
  assert(app_view != nullptr);

  app_view->setColorPixelFormat(PixelFormatBGRA8Unorm_sRGB);
  app_view->setClearColor(MTL::ClearColor::Make(0.5, 0.5, 0.5, 1.0));

  app_window->setContentView(app_view /*pContentView=*/);
  app_window->setTitle(NS::String::string("Welcome to the other side", UTF8StringEncoding));
  app_window->makeKeyAndOrderFront(nullptr /*pSender=*/);

  app->activateIgnoringOtherApps(true);

  //
  // Renders phase.
  //

  Renderer *renderer = new Renderer(mtl_dev.get(), mtl_cmd_queue, mtl_render_pstates, mtl_txt);
  app_view->setDelegate(renderer);
  app_view->setPaused(false);
  app_view->setEnableSetNeedsDisplay(false);
  bool can_enable_mouse_monitor = install_mouse_click_monitor(reinterpret_cast<void *>(app_view), move_fg_obj_by_mouse_click, renderer);
  if (!can_enable_mouse_monitor)
    std::cerr << "Could not install mouse-click monitor\n";

  app->run(); // @Note: Triggering signal.

  remove_mouse_click_monitor();
  delete renderer;

  mtl_draw_vert_window_func->release();
  mtl_draw_frag_window_func->release();
  mtl_draw_vert_triangle_func->release();
  mtl_draw_frag_triangle_func->release();
  mtl_draw_vert_triangle_outline_func->release();
  mtl_draw_frag_triangle_outline_func->release();

  app_view->release();
  app_window->release();
  app->release();

  // ----- //

  mtl_lib->release();
  mtl_dev->release();

  res_pool->release();
}
