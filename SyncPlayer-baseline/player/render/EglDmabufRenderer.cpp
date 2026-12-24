#include "EglDmabufRenderer.h"

#if defined(SP_HAVE_EGL_DMABUF)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "syncplayer/log/Log.h"

// eglext.h 较旧时补齐 DMA-BUF 导入所需记号（均为 Khronos 规范值）。
#ifndef EGL_LINUX_DMA_BUF_EXT
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#endif
#ifndef EGL_LINUX_DRM_FOURCC_EXT
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#endif
#ifndef EGL_DMA_BUF_PLANE0_FD_EXT
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#endif
#ifndef EGL_DMA_BUF_PLANE0_OFFSET_EXT
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#endif
#ifndef EGL_DMA_BUF_PLANE0_PITCH_EXT
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#endif
#ifndef EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#endif
#ifndef EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#endif
#ifndef EGL_PLATFORM_X11_KHR
#define EGL_PLATFORM_X11_KHR 0x31D5
#endif

namespace syncplayer::player::render {
namespace {

// 与 drm_fourcc.h 中的 fourcc 常量一致，避免额外依赖 libdrm 头文件。
constexpr EGLint kDrmFormatR8 = 0x20203852;   // 'R','8',' '
constexpr EGLint kDrmFormatGr88 = 0x38385247; // 'G','R','8','8'

// GLES2 的 GL_EXT_unpack_subimage：按行跨度上传非紧凑平面。
constexpr GLenum kUnpackRowLengthExt = 0x0CF2;

// 进程同时加载了 libGL（Qt/GLX）与 libGLESv2，二者导出同名 GL 符号，
// 直接调用会按加载顺序绑定到非当前上下文的实现。统一改用 eglGetProcAddress
// 解析到当前 EGL 上下文对应的入口（设备支持 EGL_KHR_get_all_proc_addresses）。
#define SP_GL_FUNCTION_LIST(X)                                                       \
    X(PFNGLCREATESHADERPROC, CreateShader, "glCreateShader")                         \
    X(PFNGLSHADERSOURCEPROC, ShaderSource, "glShaderSource")                         \
    X(PFNGLCOMPILESHADERPROC, CompileShader, "glCompileShader")                      \
    X(PFNGLGETSHADERIVPROC, GetShaderiv, "glGetShaderiv")                            \
    X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog, "glGetShaderInfoLog")             \
    X(PFNGLDELETESHADERPROC, DeleteShader, "glDeleteShader")                         \
    X(PFNGLCREATEPROGRAMPROC, CreateProgram, "glCreateProgram")                      \
    X(PFNGLATTACHSHADERPROC, AttachShader, "glAttachShader")                         \
    X(PFNGLLINKPROGRAMPROC, LinkProgram, "glLinkProgram")                            \
    X(PFNGLDELETEPROGRAMPROC, DeleteProgram, "glDeleteProgram")                      \
    X(PFNGLGETPROGRAMIVPROC, GetProgramiv, "glGetProgramiv")                         \
    X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog, "glGetProgramInfoLog")          \
    X(PFNGLGETATTRIBLOCATIONPROC, GetAttribLocation, "glGetAttribLocation")          \
    X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation, "glGetUniformLocation")       \
    X(PFNGLUSEPROGRAMPROC, UseProgram, "glUseProgram")                               \
    X(PFNGLUNIFORM1IPROC, Uniform1i, "glUniform1i")                                  \
    X(PFNGLUNIFORM1FPROC, Uniform1f, "glUniform1f")                                  \
    X(PFNGLACTIVETEXTUREPROC, ActiveTexture, "glActiveTexture")                      \
    X(PFNGLBINDTEXTUREPROC, BindTexture, "glBindTexture")                            \
    X(PFNGLTEXPARAMETERIPROC, TexParameteri, "glTexParameteri")                      \
    X(PFNGLTEXIMAGE2DPROC, TexImage2D, "glTexImage2D")                               \
    X(PFNGLPIXELSTOREIPROC, PixelStorei, "glPixelStorei")                            \
    X(PFNGLGENTEXTURESPROC, GenTextures, "glGenTextures")                            \
    X(PFNGLDELETETEXTURESPROC, DeleteTextures, "glDeleteTextures")                   \
    X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers, "glGenFramebuffers")                \
    X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer, "glBindFramebuffer")                \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D, "glFramebufferTexture2D") \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus,                       \
      "glCheckFramebufferStatus")                                                    \
    X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers, "glDeleteFramebuffers")       \
    X(PFNGLVIEWPORTPROC, Viewport, "glViewport")                                     \
    X(PFNGLCLEARCOLORPROC, ClearColor, "glClearColor")                               \
    X(PFNGLCLEARPROC, Clear, "glClear")                                              \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray,                     \
      "glEnableVertexAttribArray")                                                   \
    X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer, "glVertexAttribPointer")    \
    X(PFNGLDRAWARRAYSPROC, DrawArrays, "glDrawArrays")                               \
    X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, DisableVertexAttribArray,                   \
      "glDisableVertexAttribArray")                                                  \
    X(PFNGLFINISHPROC, Finish, "glFinish")                                           \
    X(PFNGLGETERRORPROC, GetError, "glGetError")                                     \
    X(PFNGLREADPIXELSPROC, ReadPixels, "glReadPixels")                               \
    X(PFNGLGETSTRINGPROC, GetString, "glGetString")

struct GlApi {
#define SP_GL_DECLARE(type, name, text) type name = nullptr;
    SP_GL_FUNCTION_LIST(SP_GL_DECLARE)
#undef SP_GL_DECLARE
};

GlApi gGl;

bool loadGlApi()
{
    bool complete = true;
#define SP_GL_LOAD(type, name, text)                                                  \
    gGl.name = reinterpret_cast<type>(eglGetProcAddress(text));                       \
    if (gGl.name == nullptr) {                                                        \
        SP_LOG_WARN(QStringLiteral("Render"),                                         \
                    QStringLiteral("dmabuf-gl 无法解析 %1").arg(QString::fromLatin1(text))); \
        complete = false;                                                             \
    }
    SP_GL_FUNCTION_LIST(SP_GL_LOAD)
#undef SP_GL_LOAD
    return complete;
}

// 之后的调用全部走解析出的入口，避免绑定到 libGL 的同名符号。
#define glCreateShader gGl.CreateShader
#define glShaderSource gGl.ShaderSource
#define glCompileShader gGl.CompileShader
#define glGetShaderiv gGl.GetShaderiv
#define glGetShaderInfoLog gGl.GetShaderInfoLog
#define glDeleteShader gGl.DeleteShader
#define glCreateProgram gGl.CreateProgram
#define glAttachShader gGl.AttachShader
#define glLinkProgram gGl.LinkProgram
#define glDeleteProgram gGl.DeleteProgram
#define glGetProgramiv gGl.GetProgramiv
#define glGetProgramInfoLog gGl.GetProgramInfoLog
#define glGetAttribLocation gGl.GetAttribLocation
#define glGetUniformLocation gGl.GetUniformLocation
#define glUseProgram gGl.UseProgram
#define glUniform1i gGl.Uniform1i
#define glUniform1f gGl.Uniform1f
#define glActiveTexture gGl.ActiveTexture
#define glBindTexture gGl.BindTexture
#define glTexParameteri gGl.TexParameteri
#define glTexImage2D gGl.TexImage2D
#define glPixelStorei gGl.PixelStorei
#define glGenTextures gGl.GenTextures
#define glGenFramebuffers gGl.GenFramebuffers
#define glBindFramebuffer gGl.BindFramebuffer
#define glFramebufferTexture2D gGl.FramebufferTexture2D
#define glCheckFramebufferStatus gGl.CheckFramebufferStatus
#define glDeleteFramebuffers gGl.DeleteFramebuffers
#define glDeleteTextures gGl.DeleteTextures
#define glViewport gGl.Viewport
#define glClearColor gGl.ClearColor
#define glClear gGl.Clear
#define glEnableVertexAttribArray gGl.EnableVertexAttribArray
#define glVertexAttribPointer gGl.VertexAttribPointer
#define glDrawArrays gGl.DrawArrays
#define glDisableVertexAttribArray gGl.DisableVertexAttribArray
#define glFinish gGl.Finish
#define glGetError gGl.GetError
#define glReadPixels gGl.ReadPixels
#define glGetString gGl.GetString

PFNEGLCREATEIMAGEKHRPROC gCreateImage = nullptr;
PFNEGLDESTROYIMAGEKHRPROC gDestroyImage = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC gImageTargetTexture = nullptr;

const char* kVertexShader =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_tex;\n"
    "varying vec2 v_tex;\n"
    "void main(){\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "  v_tex = a_tex;\n"
    "}\n";

// Y/UV 双纹理 YUV→RGB：系数与范围由 uniform 传入（BT.601/709/2020，limited/full）。
const char* kYuvFragmentShader =
    "precision mediump float;\n"
    "varying vec2 v_tex;\n"
    "uniform sampler2D u_texY;\n"
    "uniform sampler2D u_texUV;\n"
    "uniform float u_yScale;\n"
    "uniform float u_yOffset;\n"
    "uniform float u_rv;\n"
    "uniform float u_gu;\n"
    "uniform float u_gv;\n"
    "uniform float u_bu;\n"
    "void main(){\n"
    "  float y = u_yScale * texture2D(u_texY, v_tex).r - u_yOffset;\n"
    "  vec2 uv = texture2D(u_texUV, v_tex).rg - vec2(0.5);\n"
    "  float r = y + u_rv * uv.y;\n"
    "  float g = y - u_gu * uv.x - u_gv * uv.y;\n"
    "  float b = y + u_bu * uv.x;\n"
    "  gl_FragColor = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);\n"
    "}\n";

const char* kRgbaFragmentShader =
    "precision mediump float;\n"
    "varying vec2 v_tex;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_swapRB;\n"
    "void main(){\n"
    "  vec3 color = texture2D(u_tex, v_tex).rgb;\n"
    "  if (u_swapRB > 0.5) color = color.bgr;\n"
    "  gl_FragColor = vec4(color, 1.0);\n"
    "}\n";

GLuint compileShader(GLenum type, const char* source)
{
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("dmabuf-gl glCreateShader 返回 0（type=%1 err=0x%2）")
                        .arg(type)
                        .arg(glGetError(), 0, 16));
        return 0;
    }
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char info[2048] = {0};
        GLsizei length = 0;
        glGetShaderInfoLog(shader, sizeof(info) - 1, &length, info);
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("dmabuf-gl %1 着色器编译失败：%2")
                        .arg(type == GL_VERTEX_SHADER ? QStringLiteral("顶点")
                                                      : QStringLiteral("片元"))
                        .arg(QString::fromUtf8(info)));
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint buildProgram(const char* vertexSource, const char* fragmentSource)
{
    GLuint vertex = compileShader(GL_VERTEX_SHADER, vertexSource);
    GLuint fragment = compileShader(GL_FRAGMENT_SHADER, fragmentSource);
    if (vertex == 0 || fragment == 0) {
        if (vertex != 0) {
            glDeleteShader(vertex);
        }
        if (fragment != 0) {
            glDeleteShader(fragment);
        }
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char info[2048] = {0};
        GLsizei length = 0;
        glGetProgramInfoLog(program, sizeof(info) - 1, &length, info);
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("dmabuf-gl 着色器链接失败：%1")
                        .arg(QString::fromUtf8(info)));
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

struct YuvColorParams {
    float yScale = 1.164f;
    float yOffset = 0.073f;
    float rv = 1.793f;
    float gu = 0.213f;
    float gv = 0.533f;
    float bu = 2.112f;
};

// 与 OffscreenRenderer 的整型系数同源：按 kr/kb 推导矩阵，limited 用 219/224 缩放。
YuvColorParams colorParamsFor(ColorMatrix matrix, bool fullRange)
{
    double kr = 0.2126;
    double kb = 0.0722;
    switch (matrix) {
    case ColorMatrix::BT601:
        kr = 0.299;
        kb = 0.114;
        break;
    case ColorMatrix::BT2020:
        kr = 0.2627;
        kb = 0.0593;
        break;
    case ColorMatrix::BT709:
    default:
        break;
    }
    const double kg = 1.0 - kr - kb;
    const double lumaScale = fullRange ? 1.0 : 255.0 / 219.0;
    const double chromaScale = fullRange ? 1.0 : 255.0 / 224.0;

    YuvColorParams params;
    params.yScale = static_cast<float>(lumaScale);
    params.yOffset = fullRange ? 0.0f : static_cast<float>(16.0 / 255.0 * lumaScale);
    params.rv = static_cast<float>(2.0 * (1.0 - kr) * chromaScale);
    params.bu = static_cast<float>(2.0 * (1.0 - kb) * chromaScale);
    params.gu = static_cast<float>(2.0 * kb * (1.0 - kb) / kg * chromaScale);
    params.gv = static_cast<float>(2.0 * kr * (1.0 - kr) / kg * chromaScale);
    return params;
}

} // namespace

struct EglDmabufRenderer::Impl {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    EGLint surfaceWidth = 0;
    EGLint surfaceHeight = 0;
    std::uintptr_t windowId = 0;

    GLuint yuvProgram = 0;
    GLuint rgbaProgram = 0;
    GLuint textureY = 0;
    GLuint textureUV = 0;
    GLuint textureCpuY = 0;
    GLuint textureCpuUV = 0;
    GLuint textureRgba = 0;

    EGLImageKHR imageY = EGL_NO_IMAGE_KHR;
    EGLImageKHR imageUV = EGL_NO_IMAGE_KHR;

    // 呈现面 8x8 灰度签名（与离屏路径 QImage::scaled(8,8) 同口径），每帧更新。
    std::string signature;
    double signaturePts = -1.0;
    bool hasSignature = false;
    // 轮播切换末帧快照：把最后一次呈现的整幅画面（含黑边）拷到自持 RGBA 纹理。
    // 解码器关闭后 dmabuf/EGLImage 会被回收，保留期间改用这张快照，避免黑屏。
    GLuint snapshotTexture = 0;
    GLuint snapshotFbo = 0;
    bool snapshotValid = false;
    int snapshotWidth = 0;
    int snapshotHeight = 0;
    bool hold = false;
    // 最近一次成功呈现的帧类型与色彩参数：快照按同样口径重绘。
    bool lastFrameValid = false;
    SurfaceType lastSurfaceType = SurfaceType::None;
    PixelFormat lastFormat = PixelFormat::Unknown;
    int lastWidth = 0;
    int lastHeight = 0;
    ColorMatrix lastMatrix = ColorMatrix::BT709;
    bool lastFullRange = false;
    // 签名用 8x8 离屏 FBO：窗口面 glReadPixels 可能读到交换链中的非当前缓冲。
    GLuint signatureFbo = 0;
    GLuint signatureTexture = 0;
    bool hasSignatureFbo = false;

    GLint attrPos = -1;
    GLint attrTex = -1;

    GLint yuvTexY = -1;
    GLint yuvTexUV = -1;
    GLint yuvYScale = -1;
    GLint yuvYOffset = -1;
    GLint yuvRv = -1;
    GLint yuvGu = -1;
    GLint yuvGv = -1;
    GLint yuvBu = -1;
    GLint rgbaTex = -1;
    GLint rgbaSwap = -1;

    bool hasDmabufImport = false;
    bool hasDmabufModifiers = false;
    bool hasUnpackSubimage = false;
    bool ready = false;

    void destroyImages()
    {
        if (imageY != EGL_NO_IMAGE_KHR) {
            gDestroyImage(display, imageY);
            imageY = EGL_NO_IMAGE_KHR;
        }
        if (imageUV != EGL_NO_IMAGE_KHR) {
            gDestroyImage(display, imageUV);
            imageUV = EGL_NO_IMAGE_KHR;
        }
    }

    void destroyGl()
    {
        destroySnapshot();
        if (textureY != 0) {
            glDeleteTextures(1, &textureY);
            textureY = 0;
        }
        if (textureUV != 0) {
            glDeleteTextures(1, &textureUV);
            textureUV = 0;
        }
        if (textureCpuY != 0) {
            glDeleteTextures(1, &textureCpuY);
            textureCpuY = 0;
        }
        if (textureCpuUV != 0) {
            glDeleteTextures(1, &textureCpuUV);
            textureCpuUV = 0;
        }
        if (textureRgba != 0) {
            glDeleteTextures(1, &textureRgba);
            textureRgba = 0;
        }
        if (signatureFbo != 0) {
            glDeleteFramebuffers(1, &signatureFbo);
            signatureFbo = 0;
            hasSignatureFbo = false;
        }
        if (signatureTexture != 0) {
            glDeleteTextures(1, &signatureTexture);
            signatureTexture = 0;
        }
        if (yuvProgram != 0) {
            glDeleteProgram(yuvProgram);
            yuvProgram = 0;
        }
        if (rgbaProgram != 0) {
            glDeleteProgram(rgbaProgram);
            rgbaProgram = 0;
        }
    }

    void teardown()
    {
        ready = false;
        if (display != EGL_NO_DISPLAY && context != EGL_NO_CONTEXT && surface != EGL_NO_SURFACE) {
            eglMakeCurrent(display, surface, surface, context);
            destroyImages();
            destroyGl();
        }
        if (display != EGL_NO_DISPLAY) {
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        if (display != EGL_NO_DISPLAY && surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, surface);
        }
        surface = EGL_NO_SURFACE;
        if (display != EGL_NO_DISPLAY && context != EGL_NO_CONTEXT) {
            eglDestroyContext(display, context);
        }
        context = EGL_NO_CONTEXT;
        if (display != EGL_NO_DISPLAY) {
            eglTerminate(display);
        }
        display = EGL_NO_DISPLAY;
        surfaceWidth = 0;
        surfaceHeight = 0;
        windowId = 0;
    }

    bool initDisplay()
    {
        EGLint major = 0;
        EGLint minor = 0;
        // 优先 X11 平台显示（EGL_DEFAULT_DISPLAY 交给 EGL 自建 X 连接），
        // 避免在本 TU 引入 Xlib 宏；失败再退回默认显示。
        auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
            eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (getPlatformDisplay != nullptr) {
            display = getPlatformDisplay(EGL_PLATFORM_X11_KHR, EGL_DEFAULT_DISPLAY, nullptr);
        }
        if (display == EGL_NO_DISPLAY) {
            display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        }
        if (display == EGL_NO_DISPLAY || !eglInitialize(display, &major, &minor)) {
            if (display != EGL_NO_DISPLAY) {
                eglTerminate(display);
            }
            display = EGL_NO_DISPLAY;
            auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
                eglGetProcAddress("eglGetPlatformDisplayEXT"));
            if (getPlatformDisplay != nullptr) {
                display = getPlatformDisplay(EGL_PLATFORM_X11_KHR, EGL_DEFAULT_DISPLAY, nullptr);
                if (display != EGL_NO_DISPLAY && eglInitialize(display, &major, &minor)) {
                    // 成功获取 X11 平台显示。
                } else {
                    if (display != EGL_NO_DISPLAY) {
                        eglTerminate(display);
                    }
                    display = EGL_NO_DISPLAY;
                }
            }
        }
        if (display == EGL_NO_DISPLAY) {
            return false;
        }

        const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
        hasDmabufImport = extensions != nullptr &&
                          std::strstr(extensions, "EGL_EXT_image_dma_buf_import") != nullptr;
        hasDmabufModifiers =
            extensions != nullptr &&
            std::strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers") != nullptr;

        gCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
        gDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
        gImageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (gCreateImage == nullptr || gDestroyImage == nullptr ||
            gImageTargetTexture == nullptr) {
            return false;
        }
        return true;
    }

    bool createContext()
    {
        EGLint configAttributes[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        EGLConfig config = nullptr;
        EGLint count = 0;
        if (!eglChooseConfig(display, configAttributes, &config, 1, &count) || count < 1) {
            EGLint fallbackAttributes[] = {
                EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                EGL_RED_SIZE, 8,
                EGL_GREEN_SIZE, 8,
                EGL_BLUE_SIZE, 8,
                EGL_NONE,
            };
            if (!eglChooseConfig(display, fallbackAttributes, &config, 1, &count) ||
                count < 1) {
                return false;
            }
        }

        const auto nativeWindow = (EGLNativeWindowType)(static_cast<std::uintptr_t>(windowId));
        surface = eglCreateWindowSurface(display, config, nativeWindow, nullptr);
        if (surface == EGL_NO_SURFACE) {
            // 视觉不匹配时逐个尝试候选配置。
            EGLint total = 0;
            if (eglGetConfigs(display, nullptr, 0, &total) && total > 0) {
                std::vector<EGLConfig> configs(static_cast<std::size_t>(total));
                EGLint obtained = 0;
                if (eglGetConfigs(display, configs.data(), total, &obtained)) {
                    for (EGLint index = 0; index < obtained && surface == EGL_NO_SURFACE;
                         ++index) {
                        EGLint renderable = 0;
                        EGLint surfaceType = 0;
                        eglGetConfigAttrib(display, configs[static_cast<std::size_t>(index)],
                                           EGL_RENDERABLE_TYPE, &renderable);
                        eglGetConfigAttrib(display, configs[static_cast<std::size_t>(index)],
                                           EGL_SURFACE_TYPE, &surfaceType);
                        if ((renderable & EGL_OPENGL_ES2_BIT) == 0 ||
                            (surfaceType & EGL_WINDOW_BIT) == 0) {
                            continue;
                        }
                        surface = eglCreateWindowSurface(
                            display, configs[static_cast<std::size_t>(index)], nativeWindow,
                            nullptr);
                        config = configs[static_cast<std::size_t>(index)];
                    }
                }
            }
        }
        if (surface == EGL_NO_SURFACE) {
            return false;
        }

        EGLint contextAttributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        eglBindAPI(EGL_OPENGL_ES_API);
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttributes);
        if (context == EGL_NO_CONTEXT) {
            return false;
        }
        if (!eglMakeCurrent(display, surface, surface, context)) {
            return false;
        }
        eglSwapInterval(display, 0);
        eglQuerySurface(display, surface, EGL_WIDTH, &surfaceWidth);
        eglQuerySurface(display, surface, EGL_HEIGHT, &surfaceHeight);
        if (!loadGlApi()) {
            return false;
        }
        // 表面先清成不透明黑再上屏：原生子窗口在首帧前就可能被显示，
        // 无合成器的 X11 下未绘制区域会直接透出桌面（启动瞬间窗口透明）。
        glViewport(0, 0, surfaceWidth, surfaceHeight);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        eglSwapBuffers(display, surface);
        SP_LOG_INFO(QStringLiteral("Render"),
                    QStringLiteral("dmabuf-gl EGL %1 / %2，GL %3 / %4（%5x%6）")
                        .arg(QString::fromUtf8(eglQueryString(display, EGL_VENDOR)))
                        .arg(QString::fromUtf8(eglQueryString(display, EGL_VERSION)))
                        .arg(QString::fromUtf8(
                            reinterpret_cast<const char*>(glGetString(GL_VENDOR))))
                        .arg(QString::fromUtf8(
                            reinterpret_cast<const char*>(glGetString(GL_RENDERER))))
                        .arg(surfaceWidth)
                        .arg(surfaceHeight));
        return true;
    }

    bool buildPrograms()
    {
        yuvProgram = buildProgram(kVertexShader, kYuvFragmentShader);
        rgbaProgram = buildProgram(kVertexShader, kRgbaFragmentShader);
        if (yuvProgram == 0 || rgbaProgram == 0) {
            SP_LOG_WARN(QStringLiteral("Render"),
                        QStringLiteral("dmabuf-gl 程序未就绪：yuv=%1 rgba=%2")
                            .arg(yuvProgram)
                            .arg(rgbaProgram));
            return false;
        }

        attrPos = glGetAttribLocation(yuvProgram, "a_pos");
        attrTex = glGetAttribLocation(yuvProgram, "a_tex");
        yuvTexY = glGetUniformLocation(yuvProgram, "u_texY");
        yuvTexUV = glGetUniformLocation(yuvProgram, "u_texUV");
        yuvYScale = glGetUniformLocation(yuvProgram, "u_yScale");
        yuvYOffset = glGetUniformLocation(yuvProgram, "u_yOffset");
        yuvRv = glGetUniformLocation(yuvProgram, "u_rv");
        yuvGu = glGetUniformLocation(yuvProgram, "u_gu");
        yuvGv = glGetUniformLocation(yuvProgram, "u_gv");
        yuvBu = glGetUniformLocation(yuvProgram, "u_bu");
        rgbaTex = glGetUniformLocation(rgbaProgram, "u_tex");
        rgbaSwap = glGetUniformLocation(rgbaProgram, "u_swapRB");

        const char* glExtensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        hasUnpackSubimage = glExtensions != nullptr &&
                            std::strstr(glExtensions, "GL_EXT_unpack_subimage") != nullptr;

        glGenTextures(1, &textureY);
        glGenTextures(1, &textureUV);
        glGenTextures(1, &textureCpuY);
        glGenTextures(1, &textureCpuUV);
        glGenTextures(1, &textureRgba);

        glGenTextures(1, &signatureTexture);
        glBindTexture(GL_TEXTURE_2D, signatureTexture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     nullptr);
        glGenFramebuffers(1, &signatureFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, signatureFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               signatureTexture, 0);
        hasSignatureFbo =
            glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        return true;
    }

    EGLImageKHR createDmabufImage(int fd, int offset, int pitch, int width, int height,
                                  EGLint fourcc, bool withModifier, std::uint64_t modifier)
    {
        EGLint attributes[20];
        int count = 0;
        auto push = [&attributes, &count](EGLint key, EGLint value) {
            attributes[count++] = key;
            attributes[count++] = value;
        };
        push(EGL_WIDTH, width);
        push(EGL_HEIGHT, height);
        push(EGL_LINUX_DRM_FOURCC_EXT, fourcc);
        push(EGL_DMA_BUF_PLANE0_FD_EXT, fd);
        push(EGL_DMA_BUF_PLANE0_OFFSET_EXT, offset);
        push(EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch);
        if (withModifier) {
            push(EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
                 static_cast<EGLint>(modifier & 0xffffffffu));
            push(EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(modifier >> 32));
        }
        attributes[count] = EGL_NONE;
        return gCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                            static_cast<EGLClientBuffer>(nullptr), attributes);
    }

    bool bindImage(GLuint texture, EGLImageKHR image)
    {
        if (image == EGL_NO_IMAGE_KHR) {
            return false;
        }
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gImageTargetTexture(GL_TEXTURE_2D, reinterpret_cast<GLeglImageOES>(image));
        return glGetError() == GL_NO_ERROR;
    }

    static void quadFor(int sourceWidth, int sourceHeight, int viewportWidth,
                        int viewportHeight, GLfloat* quad)
    {
        const float scale = std::min(float(viewportWidth) / float(sourceWidth),
                                     float(viewportHeight) / float(sourceHeight));
        const float drawWidth = sourceWidth * scale;
        const float drawHeight = sourceHeight * scale;
        const float leftPx = (viewportWidth - drawWidth) * 0.5f;
        const float topPx = (viewportHeight - drawHeight) * 0.5f;

        const float left = leftPx / viewportWidth * 2.0f - 1.0f;
        const float right = (leftPx + drawWidth) / viewportWidth * 2.0f - 1.0f;
        const float top = 1.0f - topPx / viewportHeight * 2.0f;
        const float bottom = 1.0f - (topPx + drawHeight) / viewportHeight * 2.0f;

        // 三角形带：左下、右下、左上、右上；纹理 v=0 在顶部。
        const GLfloat vertices[] = {
            left,  bottom, 0.0f, 1.0f,
            right, bottom, 1.0f, 1.0f,
            left,  top,    0.0f, 0.0f,
            right, top,    1.0f, 0.0f,
        };
        std::memcpy(quad, vertices, sizeof(vertices));
    }

    // 把当前帧按整幅内容渲染到 8x8 FBO 再读回，得到与离屏路径
    // QImage::scaled(8,8) 同口径的灰度签名（不受窗口面交换链影响）。
    std::string captureSignature(ColorMatrix matrix, bool fullRange)
    {
        static const char* kHex = "0123456789abcdef";
        if (!hasSignatureFbo) {
            return {};
        }
        glBindFramebuffer(GL_FRAMEBUFFER, signatureFbo);
        glViewport(0, 0, 8, 8);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        // 与主播端 QImage::scaled(8,8, FastTransformation) 口径对齐：亮度点采样
        // （NEAREST），色度保持线性（与 swscale 的色度上采样一致）。
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, textureY);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        // source 传 1x1、viewport 8x8：quad 铺满，纹理 0..1 整体缩放到 8x8。
        drawYuvTextures(textureY, textureUV, 1, 1, matrix, fullRange, 8, 8);
        glBindTexture(GL_TEXTURE_2D, textureY);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glFinish();
        unsigned char pixels[8 * 8 * 4] = {0};
        glReadPixels(0, 0, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, surfaceWidth, surfaceHeight);
        std::string result;
        result.reserve(64);
        for (int y = 0; y < 8; ++y) {
            // glReadPixels 自下而上，签名按显示顺序（自上而下）输出。
            const int row = 7 - y;
            for (int x = 0; x < 8; ++x) {
                const unsigned char* px = pixels + (row * 8 + x) * 4;
                const int gray = (px[0] * 11 + px[1] * 16 + px[2] * 5) / 32;
                result.push_back(kHex[(gray >> 4) & 0xF]);
            }
        }
        return result;
    }

    void drawRgbaTexture(GLuint texture, int sourceWidth, int sourceHeight, bool swapRedBlue,
                         int viewportWidth, int viewportHeight)
    {
        glUseProgram(rgbaProgram);
        glUniform1i(rgbaTex, 0);
        glUniform1f(rgbaSwap, swapRedBlue ? 1.0f : 0.0f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        GLfloat quad[16];
        quadFor(sourceWidth, sourceHeight, viewportWidth, viewportHeight, quad);
        drawQuad(quad);
    }

    void destroySnapshot()
    {
        if (snapshotFbo != 0) {
            glDeleteFramebuffers(1, &snapshotFbo);
            snapshotFbo = 0;
        }
        if (snapshotTexture != 0) {
            glDeleteTextures(1, &snapshotTexture);
            snapshotTexture = 0;
        }
        snapshotValid = false;
        snapshotWidth = 0;
        snapshotHeight = 0;
    }

    bool ensureSnapshot()
    {
        if (surfaceWidth <= 0 || surfaceHeight <= 0) {
            return false;
        }
        if (snapshotTexture != 0 && snapshotWidth == surfaceWidth &&
            snapshotHeight == surfaceHeight) {
            return true;
        }
        destroySnapshot();
        glGenTextures(1, &snapshotTexture);
        glBindTexture(GL_TEXTURE_2D, snapshotTexture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, surfaceWidth, surfaceHeight, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glGenFramebuffers(1, &snapshotFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, snapshotFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               snapshotTexture, 0);
        const bool complete =
            glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        if (!complete) {
            SP_LOG_WARN(QStringLiteral("Render"),
                        QStringLiteral("hold 快照 FBO 不完整，放弃快照"));
            destroySnapshot();
            return false;
        }
        snapshotWidth = surfaceWidth;
        snapshotHeight = surfaceHeight;
        return true;
    }

    // 把最后一次呈现的内容按当前窗口布局（含黑边）重绘到快照纹理。
    // 调用时机在解码器关闭之前：此时 dmabuf 纹理仍然有效。
    void captureSnapshot()
    {
        SP_LOG_INFO(QStringLiteral("Render"),
                    QStringLiteral("hold 快照 捕获入口（有效帧=%1 表面类型=%2）")
                        .arg(lastFrameValid ? 1 : 0)
                        .arg(static_cast<int>(lastSurfaceType)));
        if (!lastFrameValid || !ensureSnapshot()) {
            return;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, snapshotFbo);
        glViewport(0, 0, snapshotWidth, snapshotHeight);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        bool ok = false;
        if (lastSurfaceType == SurfaceType::Dmabuf) {
            ok = drawYuvTextures(textureY, textureUV, lastWidth, lastHeight, lastMatrix,
                                 lastFullRange, snapshotWidth, snapshotHeight);
        } else if (lastSurfaceType == SurfaceType::None && lastFormat == PixelFormat::NV12) {
            ok = drawYuvTextures(textureCpuY, textureCpuUV, lastWidth, lastHeight, lastMatrix,
                                 lastFullRange, snapshotWidth, snapshotHeight);
        } else if (lastSurfaceType == SurfaceType::None &&
                   (lastFormat == PixelFormat::RGBA8 || lastFormat == PixelFormat::BGRA8)) {
            drawRgbaTexture(textureRgba, lastWidth, lastHeight,
                            lastFormat == PixelFormat::BGRA8, snapshotWidth, snapshotHeight);
            ok = glGetError() == GL_NO_ERROR;
        }
        glFinish();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, surfaceWidth, surfaceHeight);
        snapshotValid = ok;
        SP_LOG_INFO(QStringLiteral("Render"),
                    QStringLiteral("hold 快照 捕获 %1x%2（源 %3x%4，结果 %5）")
                        .arg(snapshotWidth)
                        .arg(snapshotHeight)
                        .arg(lastWidth)
                        .arg(lastHeight)
                        .arg(ok ? QStringLiteral("成功") : QStringLiteral("失败")));
    }

    // 把快照整幅贴回窗口（快照已含黑边，按 full viewport 绘制）。
    void drawSnapshot()
    {
        if (!snapshotValid) {
            return;
        }
        glViewport(0, 0, surfaceWidth, surfaceHeight);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        drawRgbaTexture(snapshotTexture, snapshotWidth, snapshotHeight, false, surfaceWidth,
                        surfaceHeight);
        glFinish();
        eglSwapBuffers(display, surface);
    }

    void drawQuad(const GLfloat* quad)
    {
        glEnableVertexAttribArray(static_cast<GLuint>(attrPos));
        glEnableVertexAttribArray(static_cast<GLuint>(attrTex));
        glVertexAttribPointer(static_cast<GLuint>(attrPos), 2, GL_FLOAT, GL_FALSE,
                              4 * sizeof(GLfloat), &quad[0]);
        glVertexAttribPointer(static_cast<GLuint>(attrTex), 2, GL_FLOAT, GL_FALSE,
                              4 * sizeof(GLfloat), &quad[2]);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(static_cast<GLuint>(attrPos));
        glDisableVertexAttribArray(static_cast<GLuint>(attrTex));
    }

    void uploadPlane(GLuint texture, GLenum format, int width, int height,
                     const std::uint8_t* data, int rowBytes)
    {
        const int bytesPerPixel = format == GL_LUMINANCE_ALPHA ? 2 : (format == GL_RGBA ? 4 : 1);
        const int packedBytes = width * bytesPerPixel;
        std::vector<std::uint8_t> packed;
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        if (rowBytes != packedBytes) {
            if (hasUnpackSubimage) {
                glPixelStorei(kUnpackRowLengthExt, rowBytes / bytesPerPixel);
                glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, format,
                             GL_UNSIGNED_BYTE, data);
                glPixelStorei(kUnpackRowLengthExt, 0);
                return;
            }
            packed.resize(std::size_t(width) * std::size_t(height) * bytesPerPixel);
            for (int row = 0; row < height; ++row) {
                std::memcpy(packed.data() + std::size_t(row) * packedBytes,
                            data + std::size_t(row) * rowBytes, std::size_t(packedBytes));
            }
            data = packed.data();
        }
        glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, format, GL_UNSIGNED_BYTE,
                     data);
    }

    bool drawYuvTextures(GLuint texY, GLuint texUV, int sourceWidth, int sourceHeight,
                         ColorMatrix matrix, bool fullRange, int viewportWidth = 0,
                         int viewportHeight = 0)
    {
        const YuvColorParams params = colorParamsFor(matrix, fullRange);
        glUseProgram(yuvProgram);
        glUniform1i(yuvTexY, 0);
        glUniform1i(yuvTexUV, 1);
        glUniform1f(yuvYScale, params.yScale);
        glUniform1f(yuvYOffset, params.yOffset);
        glUniform1f(yuvRv, params.rv);
        glUniform1f(yuvGu, params.gu);
        glUniform1f(yuvGv, params.gv);
        glUniform1f(yuvBu, params.bu);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texY);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, texUV);

        GLfloat quad[16];
        quadFor(sourceWidth, sourceHeight, viewportWidth > 0 ? viewportWidth : surfaceWidth,
                viewportHeight > 0 ? viewportHeight : surfaceHeight, quad);
        drawQuad(quad);
        glActiveTexture(GL_TEXTURE0);
        return glGetError() == GL_NO_ERROR;
    }

    bool presentDmabuf(const FrameDescriptor& frame)
    {
        if (!hasDmabufImport || frame.dmabufPlaneCount < 2 || frame.width <= 0 ||
            frame.height <= 0) {
            return false;
        }
        const DmabufPlane& yPlane = frame.dmabufPlanes[0];
        const DmabufPlane& uvPlane = frame.dmabufPlanes[1];
        if (yPlane.fd < 0 || uvPlane.fd < 0) {
            return false;
        }
        const bool withModifier = hasDmabufModifiers && frame.dmabufModifier != 0;
        imageY = createDmabufImage(yPlane.fd, yPlane.offset, yPlane.pitch, frame.width,
                                   frame.height, kDrmFormatR8, withModifier,
                                   frame.dmabufModifier);
        if (imageY == EGL_NO_IMAGE_KHR && withModifier) {
            imageY = createDmabufImage(yPlane.fd, yPlane.offset, yPlane.pitch, frame.width,
                                       frame.height, kDrmFormatR8, false, 0);
        }
        if (imageY == EGL_NO_IMAGE_KHR) {
            return false;
        }
        imageUV = createDmabufImage(uvPlane.fd, uvPlane.offset, uvPlane.pitch, frame.width / 2,
                                    frame.height / 2, kDrmFormatGr88, withModifier,
                                    frame.dmabufModifier);
        if (imageUV == EGL_NO_IMAGE_KHR && withModifier) {
            imageUV = createDmabufImage(uvPlane.fd, uvPlane.offset, uvPlane.pitch,
                                        frame.width / 2, frame.height / 2, kDrmFormatGr88,
                                        false, 0);
        }
        if (imageUV == EGL_NO_IMAGE_KHR) {
            return false;
        }
        if (!bindImage(textureY, imageY) || !bindImage(textureUV, imageUV)) {
            return false;
        }
        return drawYuvTextures(textureY, textureUV, frame.width, frame.height,
                               frame.colorMatrix, frame.fullRange);
    }

    bool presentCpuNv12(const FrameDescriptor& frame)
    {
        if (frame.data[0] == nullptr || frame.data[1] == nullptr || frame.width <= 0 ||
            frame.height <= 0) {
            return false;
        }
        const int yStride = frame.stride[0] > 0 ? frame.stride[0] : frame.width;
        const int uvStride = frame.stride[1] > 0 ? frame.stride[1] : frame.width;
        uploadPlane(textureCpuY, GL_LUMINANCE, frame.width, frame.height, frame.data[0],
                    yStride);
        uploadPlane(textureCpuUV, GL_LUMINANCE_ALPHA, frame.width / 2, frame.height / 2,
                    frame.data[1], uvStride);
        return drawYuvTextures(textureCpuY, textureCpuUV, frame.width, frame.height,
                               frame.colorMatrix, frame.fullRange);
    }

    bool presentCpuRgb(const FrameDescriptor& frame, bool swapRedBlue)
    {
        if (frame.data[0] == nullptr || frame.width <= 0 || frame.height <= 0) {
            return false;
        }
        const int stride = frame.stride[0] > 0 ? frame.stride[0] : frame.width * 4;
        uploadPlane(textureRgba, GL_RGBA, frame.width, frame.height, frame.data[0], stride);

        glUseProgram(rgbaProgram);
        glUniform1i(rgbaTex, 0);
        glUniform1f(rgbaSwap, swapRedBlue ? 1.0f : 0.0f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, textureRgba);

        GLfloat quad[16];
        quadFor(frame.width, frame.height, surfaceWidth, surfaceHeight, quad);
        drawQuad(quad);
        return glGetError() == GL_NO_ERROR;
    }
};

EglDmabufRenderer::EglDmabufRenderer() : impl_(new Impl()) {}

EglDmabufRenderer::~EglDmabufRenderer()
{
    if (impl_) {
        impl_->teardown();
    }
}

bool EglDmabufRenderer::configure(const PresenterConfig& config)
{
    if (!config.enableGpu || config.targetHandle == nullptr || config.width <= 0 ||
        config.height <= 0) {
        return false;
    }
    const std::uintptr_t windowId = reinterpret_cast<std::uintptr_t>(config.targetHandle);
    if (impl_->ready && impl_->windowId == windowId) {
        return true;
    }

    impl_->teardown();
    impl_->windowId = windowId;
    if (!impl_->initDisplay()) {
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("dmabuf-gl 初始化失败：无法获取 EGL 显示"));
        impl_->teardown();
        return false;
    }
    if (!impl_->createContext()) {
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("dmabuf-gl 初始化失败：EGL 窗口表面/上下文创建失败"));
        impl_->teardown();
        return false;
    }
    if (!impl_->buildPrograms()) {
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("dmabuf-gl 初始化失败：着色器编译失败"));
        impl_->teardown();
        return false;
    }
    impl_->ready = true;
    SP_LOG_INFO(QStringLiteral("Render"),
                QStringLiteral("dmabuf-gl 初始化完成（窗口 %1，GL %2）")
                    .arg(static_cast<qulonglong>(windowId))
                    .arg(QString::fromUtf8(
                        reinterpret_cast<const char*>(glGetString(GL_VERSION)))));
    return true;
}

PresentResult EglDmabufRenderer::present(const FrameDescriptor& frame)
{
    Impl& impl = *impl_;
    if (!impl.ready) {
        return PresentResult::Failed;
    }
    if (!eglMakeCurrent(impl.display, impl.surface, impl.surface, impl.context)) {
        return PresentResult::Failed;
    }

    // 上一帧的 EGLImage 已在上次 present 的 glFinish 之后完成读取，此处再销毁。
    impl.destroyImages();
    eglQuerySurface(impl.display, impl.surface, EGL_WIDTH, &impl.surfaceWidth);
    eglQuerySurface(impl.display, impl.surface, EGL_HEIGHT, &impl.surfaceHeight);
    if (impl.surfaceWidth <= 0 || impl.surfaceHeight <= 0) {
        return PresentResult::Failed;
    }
    glViewport(0, 0, impl.surfaceWidth, impl.surfaceHeight);
    while (glGetError() != GL_NO_ERROR) {
    }
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);


    bool drawn = false;
    if (frame.surfaceType == SurfaceType::Dmabuf) {
        if (frame.format != PixelFormat::NV12) {
            return PresentResult::Unsupported;
        }
        drawn = impl.presentDmabuf(frame);
    } else if (frame.surfaceType == SurfaceType::None && frame.format == PixelFormat::NV12) {
        drawn = impl.presentCpuNv12(frame);
    } else if (frame.surfaceType == SurfaceType::None &&
               (frame.format == PixelFormat::RGBA8 ||
                frame.format == PixelFormat::BGRA8)) {
        drawn = impl.presentCpuRgb(frame, frame.format == PixelFormat::BGRA8);
    } else {
        return PresentResult::Unsupported;
    }

    // 无论成功与否都交换，保证黑底可见；glFinish 确保 dmabuf 读取完成后调用方才能释放。
    glFinish();
    if (drawn) {
        // 记录最近一次成功呈现的帧，供 hold 快照按同样口径重绘。
        impl.lastFrameValid = true;
        impl.lastSurfaceType = frame.surfaceType;
        impl.lastFormat = frame.format;
        impl.lastWidth = frame.width;
        impl.lastHeight = frame.height;
        impl.lastMatrix = frame.colorMatrix;
        impl.lastFullRange = frame.fullRange;
        if (impl.snapshotValid) {
            // 新素材首帧已呈现：切回实时纹理，释放轮播切换快照。
            impl.destroySnapshot();
            SP_LOG_INFO(QStringLiteral("Render"),
                        QStringLiteral("hold 快照 释放（新首帧已呈现）"));
        }
    }
    if (drawn && frame.surfaceType == SurfaceType::Dmabuf) {
        // 每帧都取一次签名，保证诊断时刻拿到的就是当前呈现帧（同帧可比）。
        impl.hasSignature = true;
        impl.signaturePts = double(frame.ptsUs) / 1000000.0;
        impl.signature = impl.captureSignature(frame.colorMatrix, frame.fullRange);
    }
    if (!eglSwapBuffers(impl.display, impl.surface)) {
        return PresentResult::Failed;
    }
    if (frame.surfaceType == SurfaceType::Dmabuf && !drawn) {
        // dmabuf 导入失败：返回 Failed 让上层按第56章 §7.1 回退 RGA→QImage 路径。
        return PresentResult::Failed;
    }
    return drawn ? PresentResult::Presented : PresentResult::Unsupported;
}

std::string EglDmabufRenderer::presentedSignature(double* ptsSeconds) const
{
    if (ptsSeconds != nullptr) {
        *ptsSeconds = -1.0;
    }
    if (impl_ != nullptr && impl_->hasSignature) {
        if (ptsSeconds != nullptr) {
            *ptsSeconds = impl_->signaturePts;
        }
        return impl_->signature;
    }
    return {};
}

void EglDmabufRenderer::flush()
{
    Impl& impl = *impl_;
    if (!impl.ready) {
        return;
    }
    if (!eglMakeCurrent(impl.display, impl.surface, impl.surface, impl.context)) {
        return;
    }
    if (impl.hold && impl.snapshotValid) {
        // 轮播切换保留期：清屏请求改为重绘快照，避免解码器关闭后画面变黑。
        impl.drawSnapshot();
        SP_LOG_INFO(QStringLiteral("Render"),
                    QStringLiteral("hold 快照 重绘（flush 被转为快照）"));
        return;
    }
    glViewport(0, 0, impl.surfaceWidth, impl.surfaceHeight);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    eglSwapBuffers(impl.display, impl.surface);
    impl.destroyImages();
}

void EglDmabufRenderer::setHoldFrame(bool hold)
{
    Impl& impl = *impl_;
    impl.hold = hold;
    if (!impl.ready) {
        return;
    }
    if (!eglMakeCurrent(impl.display, impl.surface, impl.surface, impl.context)) {
        return;
    }
    if (!hold) {
        if (impl.snapshotValid) {
            impl.destroySnapshot();
            SP_LOG_INFO(QStringLiteral("Render"), QStringLiteral("hold 快照 释放"));
        }
        return;
    }
    // 立即固化当前画面并上屏：此后即使解码器关闭、dmabuf 被回收，屏幕仍是这张快照。
    impl.captureSnapshot();
    impl.drawSnapshot();
}

void EglDmabufRenderer::repaintHeldFrame()
{
    Impl& impl = *impl_;
    if (!impl.ready || !impl.hold || !impl.snapshotValid) {
        return;
    }
    if (!eglMakeCurrent(impl.display, impl.surface, impl.surface, impl.context)) {
        return;
    }
    impl.drawSnapshot();
}

PresenterCaps EglDmabufRenderer::caps() const
{
    PresenterCaps capabilities;
    capabilities.surfaces = {SurfaceType::Dmabuf};
    capabilities.formats = {PixelFormat::NV12, PixelFormat::RGBA8, PixelFormat::BGRA8};
    return capabilities;
}

} // namespace syncplayer::player::render

#else // !SP_HAVE_EGL_DMABUF

namespace syncplayer::player::render {

struct EglDmabufRenderer::Impl {
};

EglDmabufRenderer::EglDmabufRenderer() : impl_(new Impl()) {}

EglDmabufRenderer::~EglDmabufRenderer() = default;

bool EglDmabufRenderer::configure(const PresenterConfig&) { return false; }

PresentResult EglDmabufRenderer::present(const FrameDescriptor&)
{
    return PresentResult::Unsupported;
}

void EglDmabufRenderer::flush() {}

void EglDmabufRenderer::setHoldFrame(bool) {}

void EglDmabufRenderer::repaintHeldFrame() {}

PresenterCaps EglDmabufRenderer::caps() const { return PresenterCaps(); }

std::string EglDmabufRenderer::presentedSignature(double* ptsSeconds) const
{
    if (ptsSeconds != nullptr) {
        *ptsSeconds = -1.0;
    }
    return {};
}

} // namespace syncplayer::player::render

#endif
