/*
 * gpu-burst: another GPU client, like a system monitor redrawing its graphs.
 *
 *   gpu-burst RENDER_NODE PERIOD_MS SECONDS [LAYERS] [LOG]
 *
 * Every PERIOD_MS it draws a burst into an offscreen 1920x1080 RGBA target
 * on its own GL context on RENDER_NODE (GBM, the platform mutter uses):
 * LAYERS times four history graphs, each an area under a curve blended over
 * the picture plus a thick polyline (triangle strips of 1920 segments), and
 * waits for the GPU (glFinish). It never presents: the GPU is the only thing
 * it shares with the compositor. LOG lines: "B n start_ns end_ns" in
 * CLOCK_MONOTONIC, the clock of presentation feedback.
 */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <fcntl.h>
#include <gbm.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define W 1920
#define H 1080
#define SEGS 1920
#define GRAPHS 4

static int64_t
now_ns (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void
die (const char *what)
{
  fprintf (stderr, "gpu-burst: %s failed (EGL 0x%x, GL 0x%x)\n",
           what, eglGetError (), glGetError ());
  exit (1);
}

static GLuint
shader (GLenum type, const char *src)
{
  GLuint s = glCreateShader (type);
  GLint ok;

  glShaderSource (s, 1, &src, NULL);
  glCompileShader (s);
  glGetShaderiv (s, GL_COMPILE_STATUS, &ok);
  if (!ok)
    die ("shader compile");
  return s;
}

static const char vs[] =
  "attribute vec2 pos;\n"
  "void main () { gl_Position = vec4 (pos, 0.0, 1.0); }\n";
/* a little per-pixel work, like antialiased cairo/GL graph rendering */
static const char fs[] =
  "precision mediump float;\n"
  "uniform vec4 color;\n"
  "void main () {\n"
  "  float g = 0.5 + 0.5 * sin (gl_FragCoord.y * 0.05);\n"
  "  gl_FragColor = vec4 (color.rgb * (0.8 + 0.2 * g), color.a);\n"
  "}\n";

int
main (int argc, char **argv)
{
  const char *node;
  int period_ms, seconds, layers;
  FILE *log = NULL;
  int fd;
  struct gbm_device *gbm;
  EGLDisplay dpy;
  EGLConfig config;
  EGLContext ctx;
  EGLint n_configs;
  PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
  GLuint prog, fbo, tex, vbo_area, vbo_line;
  GLint pos_loc, color_loc;
  static GLfloat area[GRAPHS][(SEGS + 1) * 4];
  static GLfloat line[GRAPHS][(SEGS + 1) * 4];
  int64_t start, next, end_time;
  int burst = 0;

  if (argc < 4)
    {
      fprintf (stderr, "usage: %s RENDER_NODE PERIOD_MS SECONDS [LAYERS] [LOG]\n",
               argv[0]);
      return 2;
    }
  node = argv[1];
  period_ms = atoi (argv[2]);
  seconds = atoi (argv[3]);
  layers = argc > 4 ? atoi (argv[4]) : 8;
  if (argc > 5 && !(log = fopen (argv[5], "w")))
    die ("log open");

  fd = open (node, O_RDWR | O_CLOEXEC);
  if (fd < 0)
    die ("open render node");
  gbm = gbm_create_device (fd);
  if (!gbm)
    die ("gbm_create_device");
  get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
    eglGetProcAddress ("eglGetPlatformDisplayEXT");
  dpy = get_platform_display (EGL_PLATFORM_GBM_KHR, gbm, NULL);
  if (!dpy || !eglInitialize (dpy, NULL, NULL))
    die ("eglInitialize");
  eglBindAPI (EGL_OPENGL_ES_API);
  if (!eglChooseConfig (dpy, (EGLint[]) {
                          EGL_SURFACE_TYPE, 0,
                          EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                          EGL_NONE }, &config, 1, &n_configs) || n_configs < 1)
    die ("eglChooseConfig");
  ctx = eglCreateContext (dpy, config, EGL_NO_CONTEXT, (EGLint[]) {
                            EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE });
  if (ctx == EGL_NO_CONTEXT ||
      !eglMakeCurrent (dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
    die ("context (needs EGL_KHR_surfaceless_context)");

  glGenTextures (1, &tex);
  glBindTexture (GL_TEXTURE_2D, tex);
  glTexImage2D (GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, NULL);
  glGenFramebuffers (1, &fbo);
  glBindFramebuffer (GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                          GL_TEXTURE_2D, tex, 0);
  if (glCheckFramebufferStatus (GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    die ("framebuffer");
  glViewport (0, 0, W, H);

  prog = glCreateProgram ();
  glAttachShader (prog, shader (GL_VERTEX_SHADER, vs));
  glAttachShader (prog, shader (GL_FRAGMENT_SHADER, fs));
  glLinkProgram (prog);
  glUseProgram (prog);
  pos_loc = glGetAttribLocation (prog, "pos");
  color_loc = glGetUniformLocation (prog, "color");
  glEnableVertexAttribArray (pos_loc);
  glEnable (GL_BLEND);
  glBlendFunc (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

  glGenBuffers (1, &vbo_area);
  glGenBuffers (1, &vbo_line);

  start = now_ns ();
  end_time = start + seconds * 1000000000LL;
  next = start;
  while (now_ns () < end_time)
    {
      struct timespec ts;
      int64_t b0, b1;
      int g, i, l;

      next += period_ms * 1000000LL;
      ts.tv_sec = next / 1000000000LL;
      ts.tv_nsec = next % 1000000000LL;
      clock_nanosleep (CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);

      b0 = now_ns ();
      /* new history: the graphs scroll by one sample per burst */
      for (g = 0; g < GRAPHS; g++)
        for (i = 0; i <= SEGS; i++)
          {
            float x = -1.0f + 2.0f * i / SEGS;
            float y = -0.9f + 0.45f * g +
                      0.2f * (0.5f + 0.5f * sinf (0.013f * (i + burst * 7) * (g + 1)) *
                              cosf (0.0071f * (i + burst * 3)));
            float base = -0.9f + 0.45f * g;

            area[g][i * 4 + 0] = x; area[g][i * 4 + 1] = base;
            area[g][i * 4 + 2] = x; area[g][i * 4 + 3] = y;
            line[g][i * 4 + 0] = x; line[g][i * 4 + 1] = y - 0.004f;
            line[g][i * 4 + 2] = x; line[g][i * 4 + 3] = y + 0.004f;
          }
      glClearColor (0.1f, 0.1f, 0.1f, 1.0f);
      glClear (GL_COLOR_BUFFER_BIT);
      for (l = 0; l < layers; l++)
        for (g = 0; g < GRAPHS; g++)
          {
            glBindBuffer (GL_ARRAY_BUFFER, vbo_area);
            glBufferData (GL_ARRAY_BUFFER, sizeof area[g], area[g], GL_STREAM_DRAW);
            glVertexAttribPointer (pos_loc, 2, GL_FLOAT, GL_FALSE, 0, NULL);
            glUniform4f (color_loc, 0.2f * g, 0.5f, 1.0f - 0.2f * g, 0.3f);
            glDrawArrays (GL_TRIANGLE_STRIP, 0, (SEGS + 1) * 2);

            glBindBuffer (GL_ARRAY_BUFFER, vbo_line);
            glBufferData (GL_ARRAY_BUFFER, sizeof line[g], line[g], GL_STREAM_DRAW);
            glVertexAttribPointer (pos_loc, 2, GL_FLOAT, GL_FALSE, 0, NULL);
            glUniform4f (color_loc, 0.2f * g, 0.9f, 1.0f - 0.2f * g, 1.0f);
            glDrawArrays (GL_TRIANGLE_STRIP, 0, (SEGS + 1) * 2);
          }
      glFinish ();
      b1 = now_ns ();
      if (log)
        {
          fprintf (log, "B %d %lld %lld\n", burst, (long long) b0, (long long) b1);
          fflush (log);
        }
      burst++;
    }
  fprintf (stderr, "gpu-burst: %d bursts\n", burst);
  return 0;
}
