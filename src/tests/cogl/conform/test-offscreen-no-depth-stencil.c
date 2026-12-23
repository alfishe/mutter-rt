/*
 * cogl_offscreen_new_with_texture_no_depth_stencil (mutter-rt): the
 * framebuffers that are only blitted to (screen cast buffers, the UI's layer
 * buffers) get no depth and stencil buffer, 4 bytes a pixel: drawing into
 * them without clipping or with a screen-aligned rectangle clip (a scissor)
 * and blitting into them must still give the right pixels.
 */
#include <cogl/cogl.h>

#include "tests/cogl-test-utils.h"

#define SIZE 64

static CoglFramebuffer *
new_fb (gboolean depth_stencil)
{
  CoglTexture *tex;
  CoglOffscreen *offscreen;
  g_autoptr (GError) error = NULL;

  tex = cogl_texture_2d_new_with_size (test_ctx, SIZE, SIZE);
  offscreen = depth_stencil ?
    cogl_offscreen_new_with_texture (tex) :
    cogl_offscreen_new_with_texture_no_depth_stencil (tex);
  g_object_unref (tex);
  g_assert_true (cogl_framebuffer_allocate (COGL_FRAMEBUFFER (offscreen), &error));
  g_assert_no_error (error);
  cogl_framebuffer_orthographic (COGL_FRAMEBUFFER (offscreen),
                                 0, 0, SIZE, SIZE, -1, 100);
  return COGL_FRAMEBUFFER (offscreen);
}

static void
fill (CoglFramebuffer *fb,
      float            x1,
      float            y1,
      float            x2,
      float            y2,
      uint8_t          r,
      uint8_t          g,
      uint8_t          b)
{
  CoglPipeline *pipeline = cogl_pipeline_new (test_ctx);
  CoglColor color;

  cogl_color_init_from_4f (&color, r / 255.f, g / 255.f, b / 255.f, 1.f);
  cogl_pipeline_set_color (pipeline, &color);
  cogl_framebuffer_draw_rectangle (fb, pipeline, x1, y1, x2, y2);
  g_object_unref (pipeline);
}

static void
test_offscreen_no_depth_stencil (void)
{
  CoglRenderer *renderer = cogl_context_get_renderer (test_ctx);
  CoglFramebuffer *plain;
  CoglFramebuffer *fb;
  CoglFramebuffer *src;
  g_autoptr (GError) error = NULL;

  if (cogl_renderer_get_driver_id (renderer) != COGL_DRIVER_ID_GL3)
    {
      g_test_skip ("Test requires OpenGL");
      return;
    }

  /* the bits query asks every attachment (depth and stencil too): one
   * that is not there must not be asked for its size (a GL error, fatal
   * in the tests); mutter 50 has no public depth bits getter */
  plain = new_fb (TRUE);
  g_assert_cmpint (cogl_framebuffer_get_red_bits (plain), >, 0);
  g_object_unref (plain);

  fb = new_fb (FALSE);
  g_assert_cmpint (cogl_framebuffer_get_red_bits (fb), >, 0);

  /* drawn without clipping */
  cogl_framebuffer_clear4f (fb, COGL_BUFFER_BIT_COLOR, 1, 0, 0, 1);
  fill (fb, 0, 0, SIZE / 2, SIZE, 0, 0, 0xff);

  /* drawn with a screen-aligned rectangle clip: a scissor, no stencil */
  cogl_framebuffer_push_rectangle_clip (fb, SIZE / 2, 0, SIZE, SIZE / 2);
  fill (fb, 0, 0, SIZE, SIZE, 0xff, 0xff, 0);
  cogl_framebuffer_pop_clip (fb);

  /* blitted into, as the screen cast and layer buffers are */
  src = new_fb (TRUE);
  cogl_framebuffer_clear4f (src, COGL_BUFFER_BIT_COLOR, 0, 1, 0, 1);
  g_assert_true (cogl_framebuffer_blit (src, fb, 0, 0,
                                        SIZE / 2, SIZE / 2,
                                        SIZE / 2, SIZE / 2, &error));
  g_assert_no_error (error);
  g_object_unref (src);

  test_utils_check_pixel_rgb (fb, SIZE / 4, SIZE / 4, 0, 0, 0xff);
  test_utils_check_pixel_rgb (fb, SIZE / 4, 3 * SIZE / 4, 0, 0, 0xff);
  test_utils_check_pixel_rgb (fb, 3 * SIZE / 4, SIZE / 4, 0xff, 0xff, 0);
  test_utils_check_pixel_rgb (fb, 3 * SIZE / 4, 3 * SIZE / 4, 0, 0xff, 0);

  g_object_unref (fb);
}

COGL_TEST_SUITE (
  g_test_add_func ("/offscreen/no-depth-stencil", test_offscreen_no_depth_stencil);
)
