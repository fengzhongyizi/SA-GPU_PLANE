#include "GpuShaderProcessor.h"

#include <QDebug>
#include <QByteArray>
#include <cstring>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
#include <linux/dma-heap.h>
#include <drm/drm_fourcc.h>

// ============================================================
// 匿名命名空间：shader 源码 + 辅助函数
// ============================================================
namespace {

// ── 顶点着色器 ─────────────────────────────────────────────
// 职责：将顶点坐标直接输出为裁剪坐标，并把纹理坐标传给片元着色器。
// 全屏四边形（Triangle Strip，4顶点）覆盖整个输出纹理。
static const char *kVertexShader =
    "attribute vec2 aPos;\n"   // 顶点位置（NDC 坐标，范围 [-1,1]）
    "attribute vec2 aTex;\n"   // 纹理坐标（范围 [0,1]）
    "varying vec2 vTex;\n"
    "void main() {\n"
    "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
    "  vTex = aTex;\n"
    "}\n";

// ── 片元着色器 ─────────────────────────────────────────────
// 职责：根据 uMode uniform 选择不同的色彩空间转换路径，
//       最终总是输出标准 RGBA（RGB888 排列）到 FBO 颜色附件（output dma-buf）。
//
// uMode 取值说明：
//   0 → BGR888 内存拷贝路径：input dma-buf 存储 BGR，直接交换 R/B 输出
//   1 → RGB8 离线路径：已上传的 GL_RGB 纹理直接输出
//   2 → YUV422（4:2:2）8/10/12bit：U/V 水平降采样 1/2
//   3 → YUV420（4:2:0）8/10/12bit：U/V 水平+垂直各降采样 1/2
//   4 → YUV444（4:4:4）8/10/12bit：无降采样
//   5 → RGB10（10bit packed RGBA4，每像素4字节存3个10bit通道）
//   6 → RGB12（12bit packed，每像素5字节存3个12bit通道，拆成low4+high1两张纹理）
//
// YUV→RGB 转换使用 BT.601 系数（full range）：
//   R = Y + 1.402*V
//   G = Y - 0.344136*U - 0.714136*V
//   B = Y + 1.772*U
//
// 高位深解包辅助函数：
//   unpackRgb10()：从 RGBA 4字节中解出指定通道的 10bit 值（Little-Endian packed）
//   unpackRgb12()：从 RGBA(4字节)+高位字节(1字节) 中解出 12bit 值
//   readYuvSample()：8bit 直接读 .r；高位深从 (hi<<8|lo) 恢复归一化值
static const char *kFragmentShader =
    "precision highp float;\n"
    "varying vec2 vTex;\n"
    "uniform sampler2D uTex;\n"       // input dma-buf 纹理（BGR888 路径）
    "uniform sampler2D uYTex;\n"      // YUV Y 平面 / RGB12 高位字节
    "uniform sampler2D uUTex;\n"      // YUV U 平面
    "uniform sampler2D uVTex;\n"      // YUV V 平面
    "uniform sampler2D uRgbTex;\n"    // RGB8/10/12 打包纹理
    "uniform vec2 uSourceSize;\n"     // 源图分辨率（宽, 高），单位像素
    "uniform vec2 uUvSize;\n"         // UV 平面分辨率（降采样后）
    "uniform int uMode;\n"            // 工作模式（见上方说明）
    "uniform int uHighBit;\n"         // 0=8bit, 1=高位深
    "uniform float uMaxValue;\n"      // 归一化分母（255/1023/4095）
    // ── RGB10 解包：从 RGBA 4字节提取 3 个 10bit 通道 ──
    "float unpackRgb10(vec4 s, int channel) {\n"
    "  float b0 = floor(s.r * 255.0 + 0.5);\n"
    "  float b1 = floor(s.g * 255.0 + 0.5);\n"
    "  float b2 = floor(s.b * 255.0 + 0.5);\n"
    "  float b3 = floor(s.a * 255.0 + 0.5);\n"
    "  if (channel == 0) {\n"
    "    return b0 + mod(b1, 4.0) * 256.0;\n"      // R: bits[0..9]
    "  }\n"
    "  if (channel == 1) {\n"
    "    return floor(b1 / 4.0) + mod(b2, 16.0) * 64.0;\n"  // G: bits[10..19]
    "  }\n"
    "  return floor(b2 / 16.0) + mod(b3, 64.0) * 16.0;\n"   // B: bits[20..29]
    "}\n"
    // ── RGB12 解包：5字节 = RGBA(4) + 高位(1), 提取 3 个 12bit 通道 ──
    "float unpackRgb12(vec4 s, float h, int channel) {\n"
    "  float b0 = floor(s.r * 255.0 + 0.5);\n"
    "  float b1 = floor(s.g * 255.0 + 0.5);\n"
    "  float b2 = floor(s.b * 255.0 + 0.5);\n"
    "  float b3 = floor(s.a * 255.0 + 0.5);\n"
    "  float b4 = floor(h * 255.0 + 0.5);\n"
    "  if (channel == 0) {\n"
    "    return b0 + mod(b1, 16.0) * 256.0;\n"     // R: 低8 + 高4
    "  }\n"
    "  if (channel == 1) {\n"
    "    return floor(b1 / 16.0) + b2 * 16.0;\n"   // G: 中间 12bit
    "  }\n"
    "  return b3 + mod(b4, 16.0) * 256.0;\n"       // B: 低8 + 高4
    "}\n"
    // ── YUV 采样：8bit 读 .r；高位深从 (hi*256+lo) 恢复 ──
    "float readYuvSample(sampler2D tex, vec2 uv) {\n"
    "  vec4 s = texture2D(tex, uv);\n"
    "  if (uHighBit == 0) {\n"
    "    return s.r;\n"
    "  }\n"
    "  float lo = floor(s.r * 255.0 + 0.5);\n"
    "  float hi = floor(s.a * 255.0 + 0.5);\n"
    "  float value = hi * 256.0 + lo;\n"
    "  return clamp(value / uMaxValue, 0.0, 1.0);\n"
    "}\n"
    "void main() {\n"
    // mode 0：BGR888 内存拷贝路径，交换 R/B
    "  if (uMode == 0) {\n"
    "    vec3 bgr = texture2D(uTex, vTex).rgb;\n"
    "    gl_FragColor = vec4(bgr.b, bgr.g, bgr.r, 1.0);\n"
    "    return;\n"
    "  }\n"
    // mode 1：RGB8，直接输出
    "  if (uMode == 1) {\n"
    "    vec3 rgb = texture2D(uRgbTex, vTex).rgb;\n"
    "    gl_FragColor = vec4(rgb, 1.0);\n"
    "    return;\n"
    "  }\n"
    // mode 5：RGB10，解包后归一化
    "  if (uMode == 5) {\n"
    "    vec4 rgbPack = texture2D(uRgbTex, vTex);\n"
    "    float r = unpackRgb10(rgbPack, 0) / 1023.0;\n"
    "    float g = unpackRgb10(rgbPack, 1) / 1023.0;\n"
    "    float b = unpackRgb10(rgbPack, 2) / 1023.0;\n"
    "    gl_FragColor = vec4(clamp(r, 0.0, 1.0), clamp(g, 0.0, 1.0), clamp(b, 0.0, 1.0), 1.0);\n"
    "    return;\n"
    "  }\n"
    // mode 6：RGB12，双纹理解包后归一化
    "  if (uMode == 6) {\n"
    "    vec4 rgbPack = texture2D(uRgbTex, vTex);\n"
    "    float hi = texture2D(uYTex, vTex).r;\n"  // 高位字节从 m_offlineYTextureId 读取
    "    float r = unpackRgb12(rgbPack, hi, 0) / 4095.0;\n"
    "    float g = unpackRgb12(rgbPack, hi, 1) / 4095.0;\n"
    "    float b = unpackRgb12(rgbPack, hi, 2) / 4095.0;\n"
    "    gl_FragColor = vec4(clamp(r, 0.0, 1.0), clamp(g, 0.0, 1.0), clamp(b, 0.0, 1.0), 1.0);\n"
    "    return;\n"
    "  }\n"
    // mode 2/3/4：YUV路径，计算正确的 Y/UV 纹理坐标后执行 BT.601 转换
    "  vec2 srcTex = vTex;\n"
    "  vec2 srcPx = srcTex * uSourceSize;\n"
    "  vec2 uvPx = srcPx;\n"
    "  if (uMode == 2) {\n"           // YUV422：U/V 水平各 /2
    "    uvPx.x = floor(srcPx.x * 0.5);\n"
    "  } else if (uMode == 3) {\n"   // YUV420：U/V 水平+垂直各 /2
    "    uvPx = floor(srcPx * 0.5);\n"
    "  }\n"                          // mode 4 (YUV444)：uvPx == srcPx，无降采样
    "  vec2 yUv  = (floor(srcPx) + vec2(0.5, 0.5)) / uSourceSize;\n"
    "  vec2 uvUv = (uvPx       + vec2(0.5, 0.5)) / uUvSize;\n"
    "  float y = readYuvSample(uYTex, yUv);\n"
    "  float u = readYuvSample(uUTex, uvUv) - 0.5;\n"  // 中心化：[0,1]→[-0.5,0.5]
    "  float v = readYuvSample(uVTex, uvUv) - 0.5;\n"
    // BT.601 Full Range YUV → RGB
    "  float r = clamp(y + 1.402 * v, 0.0, 1.0);\n"
    "  float g = clamp(y - 0.344136 * u - 0.714136 * v, 0.0, 1.0);\n"
    "  float b = clamp(y + 1.772 * u, 0.0, 1.0);\n"
    "  gl_FragColor = vec4(r, g, b, 1.0);\n"
    "}\n";

// ── 编译单个 GLSL shader ────────────────────────────────────
// type：GL_VERTEX_SHADER 或 GL_FRAGMENT_SHADER
// 返回 shader 对象 ID，失败返回 0
GLuint compileShader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        return 0;
    }

    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled == GL_TRUE) {
        return shader;
    }

    GLint logLen = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
    if (logLen > 1) {
        QByteArray log(logLen, 0);
        glGetShaderInfoLog(shader, logLen, nullptr, log.data());
        qWarning() << "[GpuShaderProcessor] shader compile failed:" << log;
    }

    glDeleteShader(shader);
    return 0;
}

// ── DMA-Heap 候选设备路径（按优先级排列）────────────────────
// CMA uncached 最优（无 CPU 缓存，GPU/DMA 访问不需 flush），
// system 作为兜底
constexpr const char *kDmaHeapCandidates[] = {
    "/dev/dma_heap/cma-uncached",
    "/dev/dma_heap/system-uncached",
    "/dev/dma_heap/cma",
    "/dev/dma_heap/system",
    "/dev/dma_heap/linux,cma",
    "/dev/dma_heap/reserved"
};

// 检查 EGL/GL 扩展字符串中是否包含指定扩展名
bool hasExtension(const char *extensions, const char *name)
{
    return (extensions != nullptr && name != nullptr && std::strstr(extensions, name) != nullptr);
}
} // namespace

// ============================================================
// [链路-3] GpuShaderProcessor::initialize()
// 调用方：ScreenshotTestManager::start()
// ============================================================
// 初始化流程（7 个阶段）：
//   1. 获取 EGL Display 并初始化（eglGetDisplay / eglInitialize）
//   2. 选择 EGL Config（RGBA8888 + GLES2 + PBuffer surface）
//   3. 创建 PBuffer surface（离屏渲染面，仅用于激活上下文，实际渲染目标是FBO）
//   4. 创建 GLES2 Context 并 MakeCurrent
//   5. 编译+链接 GLSL shader program（buildShaders）
//   6. 分配两块 dma-buf（input + output，各 width*height*3 字节）
//        通过 /dev/dma_heap IOCTL 分配，再 mmap 到进程地址空间
//   7. 将两块 dma-buf 各包装为 EGLImage（EGL_LINUX_DMA_BUF_EXT）
//        再绑定为 GL 纹理（glEGLImageTargetTexture2DOES）
//   8. 创建 FBO，将 output texture 绑定为颜色附件（shader 输出写这里）
GpuShaderProcessor::GpuShaderProcessor()
    : m_ready(false)
    , m_width(0)
    , m_height(0)
    , m_eglDisplay(EGL_NO_DISPLAY)
    , m_eglContext(EGL_NO_CONTEXT)
    , m_eglSurface(EGL_NO_SURFACE)
    , m_eglConfig(nullptr)
    , m_inputEglImage(EGL_NO_IMAGE_KHR)
    , m_outputEglImage(EGL_NO_IMAGE_KHR)
    , m_inputMapped(nullptr)
    , m_outputMapped(nullptr)
    , m_inputMappedSize(0)
    , m_outputMappedSize(0)
    , m_inputFd(-1)
    , m_outputFd(-1)
    , m_outputStrideBytes(0)
    , m_programId(0)
    , m_vertexShaderId(0)
    , m_fragmentShaderId(0)
    , m_fboId(0)
    , m_colorRenderbufferId(0)
    , m_inputTextureId(0)
    , m_outputTextureId(0)
    , m_offlineYTextureId(0)
    , m_offlineUTextureId(0)
    , m_offlineVTextureId(0)
    , m_offlineRgbTextureId(0)
{
}

GpuShaderProcessor::~GpuShaderProcessor()
{
    releaseHandles();
}

bool GpuShaderProcessor::initialize(int width, int height)
{
    releaseHandles();

    if (width <= 0 || height <= 0) {
        qWarning() << "[GpuShaderProcessor] invalid size" << width << height;
        return false;
    }

    m_width = width;
    m_height = height;
    // output stride = width * 3（RGB888，无填充）
    m_outputStrideBytes = width * 3;

    // ── 阶段1：获取并初始化 EGL Display ────────────────────────
    m_eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (m_eglDisplay == EGL_NO_DISPLAY) {
        qWarning() << "[GpuShaderProcessor] eglGetDisplay failed";
        releaseHandles();
        return false;
    }

    if (eglInitialize(m_eglDisplay, nullptr, nullptr) != EGL_TRUE) {
        qWarning() << "[GpuShaderProcessor] eglInitialize failed";
        releaseHandles();
        return false;
    }

    // ── 阶段2：选择 EGL Config（GLES2 + PBuffer + RGBA8888）─────
    static const EGLint kConfigAttribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };

    EGLint numConfigs = 0;
    if (eglChooseConfig(m_eglDisplay, kConfigAttribs, &m_eglConfig, 1, &numConfigs) != EGL_TRUE ||
        numConfigs < 1) {
        qWarning() << "[GpuShaderProcessor] eglChooseConfig failed";
        releaseHandles();
        return false;
    }

    // ── 阶段3：创建 PBuffer surface ────────────────────────────
    // PBuffer 仅作为激活上下文的"占位"surface，实际渲染输出到 FBO
    const EGLint pbufferAttribs[] = {
        EGL_WIDTH, m_width,
        EGL_HEIGHT, m_height,
        EGL_NONE
    };
    m_eglSurface = eglCreatePbufferSurface(m_eglDisplay, m_eglConfig, pbufferAttribs);
    if (m_eglSurface == EGL_NO_SURFACE) {
        qWarning() << "[GpuShaderProcessor] eglCreatePbufferSurface failed";
        releaseHandles();
        return false;
    }

    if (eglBindAPI(EGL_OPENGL_ES_API) != EGL_TRUE) {
        qWarning() << "[GpuShaderProcessor] eglBindAPI(EGL_OPENGL_ES_API) failed";
        releaseHandles();
        return false;
    }

    // ── 阶段4：创建 GLES2 Context 并激活 ────────────────────────
    // EGL_CONTEXT_CLIENT_VERSION=2 → GLES 2.0
    // 使用独立上下文，不与 Qt Quick 的渲染线程竞争
    const EGLint contextAttribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };
    m_eglContext = eglCreateContext(m_eglDisplay, m_eglConfig, EGL_NO_CONTEXT, contextAttribs);
    if (m_eglContext == EGL_NO_CONTEXT) {
        qWarning() << "[GpuShaderProcessor] eglCreateContext failed";
        releaseHandles();
        return false;
    }

    if (eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext) != EGL_TRUE) {
        qWarning() << "[GpuShaderProcessor] eglMakeCurrent failed";
        releaseHandles();
        return false;
    }

    // ── 阶段5：编译 shader + 链接 program ────────────────────────
    if (!buildShaders()) {
        releaseHandles();
        return false;
    }

    // ── 阶段6：分配两块 dma-buf ──────────────────────────────────
    // 每块大小 = width * height * 3（RGB888，无填充）
    // input dma-buf：CPU 写原始像素，GPU 作为输入纹理读取
    // output dma-buf：GPU shader 输出，Qt Quick 的 EGLImage 直接引用（零拷贝）
    const std::size_t frameBytes = static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) * 3u;
    const char *inputHeapPath = nullptr;
    const char *outputHeapPath = nullptr;
    if (!allocateDmaBuffer(frameBytes, m_inputFd, m_inputMapped, inputHeapPath)) {
        qWarning() << "[GpuShaderProcessor] allocate input dma-buf failed";
        releaseHandles();
        return false;
    }
    m_inputMappedSize = frameBytes;

    if (!allocateDmaBuffer(frameBytes, m_outputFd, m_outputMapped, outputHeapPath)) {
        qWarning() << "[GpuShaderProcessor] allocate output dma-buf failed";
        releaseHandles();
        return false;
    }
    m_outputMappedSize = frameBytes;

    qDebug() << "[GpuShaderProcessor] input dma-buf allocated from"
             << (inputHeapPath ? inputHeapPath : "<unknown>")
             << "fd=" << m_inputFd << "size=" << m_inputMappedSize;
    qDebug() << "[GpuShaderProcessor] output dma-buf allocated from"
             << (outputHeapPath ? outputHeapPath : "<unknown>")
             << "fd=" << m_outputFd << "size=" << m_outputMappedSize;

    // ── 扩展可用性探测（仅打印日志，下面强制要求） ─────────────
    const char *eglExt = eglQueryString(m_eglDisplay, EGL_EXTENSIONS);
    const char *glExt = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
    const bool hasDmaBufImport = hasExtension(eglExt, "EGL_EXT_image_dma_buf_import");
    const bool hasDmaBufModifiers = hasExtension(eglExt, "EGL_EXT_image_dma_buf_import_modifiers");
    const bool hasGlOesEglImage = hasExtension(glExt, "GL_OES_EGL_image");
    const bool hasGlOesEglImageExternal = hasExtension(glExt, "GL_OES_EGL_image_external");

    qDebug() << "[GpuShaderProcessor][Probe] EGL_EXT_image_dma_buf_import=" << (hasDmaBufImport ? "yes" : "no")
             << "EGL_EXT_image_dma_buf_import_modifiers=" << (hasDmaBufModifiers ? "yes" : "no")
             << "GL_OES_EGL_image=" << (hasGlOesEglImage ? "yes" : "no")
             << "GL_OES_EGL_image_external=" << (hasGlOesEglImageExternal ? "yes" : "no");

    // ── 阶段7：将 dma-buf 包装为 EGLImage → 绑定为 GL 纹理 ──────
    // EGL_LINUX_DMA_BUF_EXT 扩展：把 dma-buf fd 导入为 EGLImage，
    // 再通过 glEGLImageTargetTexture2DOES 绑定为 TEXTURE_2D，
    // 这样 shader 可以直接采样 dma-buf 的内容，无需额外内存拷贝
    PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHRFn =
        reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHRFn =
        reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEglImageTargetTexture2DOESFn =
        reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));

    if (!eglCreateImageKHRFn || !eglDestroyImageKHRFn || !glEglImageTargetTexture2DOESFn) {
        qWarning() << "[GpuShaderProcessor] required EGLImage/OES functions unavailable";
        releaseHandles();
        return false;
    }

    // input dma-buf → EGLImage（DRM_FORMAT_BGR888）→ m_inputTextureId
    const EGLint inputImageAttrs[] = {
        EGL_WIDTH, m_width,
        EGL_HEIGHT, m_height,
        EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_BGR888,
        EGL_DMA_BUF_PLANE0_FD_EXT, m_inputFd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, m_width * 3,
        EGL_NONE
    };
    m_inputEglImage = eglCreateImageKHRFn(m_eglDisplay,
                                           EGL_NO_CONTEXT,
                                           EGL_LINUX_DMA_BUF_EXT,
                                           nullptr,
                                           inputImageAttrs);
    if (m_inputEglImage == EGL_NO_IMAGE_KHR) {
        qWarning() << "[GpuShaderProcessor] create input EGLImage failed, eglError=0x"
                   << QString::number(static_cast<uint>(eglGetError()), 16);
        releaseHandles();
        return false;
    }

    // output dma-buf → EGLImage（DRM_FORMAT_RGB888）→ m_outputTextureId
    const EGLint outputImageAttrs[] = {
        EGL_WIDTH, m_width,
        EGL_HEIGHT, m_height,
        EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_RGB888,
        EGL_DMA_BUF_PLANE0_FD_EXT, m_outputFd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, m_outputStrideBytes,
        EGL_NONE
    };
    m_outputEglImage = eglCreateImageKHRFn(m_eglDisplay,
                                            EGL_NO_CONTEXT,
                                            EGL_LINUX_DMA_BUF_EXT,
                                            nullptr,
                                            outputImageAttrs);
    if (m_outputEglImage == EGL_NO_IMAGE_KHR) {
        qWarning() << "[GpuShaderProcessor] create output EGLImage failed, eglError=0x"
                   << QString::number(static_cast<uint>(eglGetError()), 16);
        releaseHandles();
        return false;
    }

    // 将两个 EGLImage 绑定为 GL 纹理（使用 OES 扩展）
    glGenTextures(1, &m_inputTextureId);
    glBindTexture(GL_TEXTURE_2D, m_inputTextureId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glEglImageTargetTexture2DOESFn(GL_TEXTURE_2D, static_cast<GLeglImageOES>(m_inputEglImage));

    glGenTextures(1, &m_outputTextureId);
    glBindTexture(GL_TEXTURE_2D, m_outputTextureId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glEglImageTargetTexture2DOESFn(GL_TEXTURE_2D, static_cast<GLeglImageOES>(m_outputEglImage));

    qDebug() << "[GpuShaderProcessor][Probe] eglCreateImageKHR(dmabuf) success";

    // ── 阶段8：创建 FBO，绑定 output texture 为颜色附件 ──────────
    // 所有 drawcall 都渲染到 FBO（离屏），输出直接写入 output dma-buf
    glGenFramebuffers(1, &m_fboId);
    glBindFramebuffer(GL_FRAMEBUFFER, m_fboId);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_outputTextureId, 0);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        qWarning() << "[GpuShaderProcessor] framebuffer incomplete";
        releaseHandles();
        return false;
    }

    // 解绑，解除上下文激活（后续每次处理时重新 MakeCurrent）
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    m_ready = true;
    qDebug() << "[GpuShaderProcessor] initialized" << m_width << "x" << m_height;
    return true;
}

// ── 数据访问接口 ───────────────────────────────────────────
unsigned char *GpuShaderProcessor::sourceMappedData()
{
    return reinterpret_cast<unsigned char *>(m_inputMapped);
}

std::size_t GpuShaderProcessor::sourceMappedSize() const
{
    return m_inputMappedSize;
}

unsigned char *GpuShaderProcessor::destinationMappedData()
{
    return reinterpret_cast<unsigned char *>(m_outputMapped);
}

std::size_t GpuShaderProcessor::destinationMappedSize() const
{
    return m_outputMappedSize;
}

int GpuShaderProcessor::destinationBufferFd() const
{
    // 对外暴露 output dma-buf fd，VideoDmabufItem 用此 fd 创建 EGLImage → [链路-9]
    return m_outputFd;
}

int GpuShaderProcessor::destinationStrideBytes() const
{
    return m_outputStrideBytes;
}

// ── 编译并链接 GLSL shader program ────────────────────────
bool GpuShaderProcessor::buildShaders()
{
    m_vertexShaderId = compileShader(GL_VERTEX_SHADER, kVertexShader);
    if (m_vertexShaderId == 0) {
        return false;
    }

    m_fragmentShaderId = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (m_fragmentShaderId == 0) {
        return false;
    }

    m_programId = glCreateProgram();
    if (m_programId == 0) {
        return false;
    }

    glAttachShader(m_programId, m_vertexShaderId);
    glAttachShader(m_programId, m_fragmentShaderId);
    // attribute 0 = aPos（顶点位置），attribute 1 = aTex（纹理坐标）
    glBindAttribLocation(m_programId, 0, "aPos");
    glBindAttribLocation(m_programId, 1, "aTex");
    glLinkProgram(m_programId);

    GLint linked = GL_FALSE;
    glGetProgramiv(m_programId, GL_LINK_STATUS, &linked);
    if (linked == GL_TRUE) {
        return true;
    }

    GLint logLen = 0;
    glGetProgramiv(m_programId, GL_INFO_LOG_LENGTH, &logLen);
    if (logLen > 1) {
        QByteArray log(logLen, 0);
        glGetProgramInfoLog(m_programId, logLen, nullptr, log.data());
        qWarning() << "[GpuShaderProcessor] program link failed:" << log;
    }

    return false;
}

// ============================================================
// [链路-6 路径A] processMappedBgr888ToRgb888Dmabuf()
// ============================================================
// 使用场景：调用方将 BGR888 原始数据直接写入 sourceMappedData() 指向的 input dma-buf，
//            再调用此函数，shader 以 mode=0 把 BGR 交换为 RGB 并输出到 output dma-buf。
// 步骤：
//   1. MakeCurrent → 激活离屏 EGL 上下文
//   2. 绑定 FBO + glViewport + 清屏
//   3. 绑定 input texture（已和 input dma-buf 通过 EGLImage 关联）
//   4. 设置 uMode=0，drawArrays 全屏四边形 → shader BRG 交换
//   5. glFinish 确保 GPU 写完 → 结果在 output dma-buf
//   6. 解绑 + 解除 MakeCurrent
bool GpuShaderProcessor::processMappedBgr888ToRgb888Dmabuf()
{
    if (!m_ready || m_inputTextureId == 0 || m_outputTextureId == 0 || m_fboId == 0) {
        return false;
    }

    if (eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext) != EGL_TRUE) {
        return false;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, m_fboId);
    glViewport(0, 0, m_width, m_height);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_inputTextureId);
    glUseProgram(m_programId);
    // mode=0：fragment shader 从 uTex 读取 BGR，交换 R/B 后输出
    glUniform1i(glGetUniformLocation(m_programId, "uMode"), 0);

    // 全屏三角形带（NDC 坐标）
    static const GLfloat vertices[] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f
    };

    static const GLfloat texCoords[] = {
        0.0f, 0.0f,
        1.0f, 0.0f,
        0.0f, 1.0f,
        1.0f, 1.0f
    };

    const GLint posLoc = glGetAttribLocation(m_programId, "aPos");
    const GLint texLoc = glGetAttribLocation(m_programId, "aTex");
    const GLint texUniform = glGetUniformLocation(m_programId, "uTex");
    glUniform1i(texUniform, 0);

    glEnableVertexAttribArray(static_cast<GLuint>(posLoc));
    glEnableVertexAttribArray(static_cast<GLuint>(texLoc));
    glVertexAttribPointer(static_cast<GLuint>(posLoc), 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glVertexAttribPointer(static_cast<GLuint>(texLoc), 2, GL_FLOAT, GL_FALSE, 0, texCoords);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);  // 执行 shader，GPU 处理完毕后结果写入 FBO（→ output dma-buf）
    glDisableVertexAttribArray(static_cast<GLuint>(posLoc));
    glDisableVertexAttribArray(static_cast<GLuint>(texLoc));

    glFinish();  // 等待 GPU 完成，确保 output dma-buf 数据已就绪

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return true;
}

// ── 上传 CPU 像素数据为 GL 纹理 ────────────────────────────
// 若 textureId==0，自动 glGenTextures 创建新纹理
// format：GL_LUMINANCE / GL_LUMINANCE_ALPHA / GL_RGB / GL_RGBA（GL_UNSIGNED_BYTE）
bool GpuShaderProcessor::uploadCpuTexture(GLuint &textureId,
                                          int width,
                                          int height,
                                          GLenum format,
                                          const void *data)
{
    if (textureId == 0) {
        glGenTextures(1, &textureId);
    }
    glBindTexture(GL_TEXTURE_2D, textureId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);  // 按 1 字节对齐，适配奇数宽度平面
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 static_cast<GLint>(format),
                 width,
                 height,
                 0,
                 format,
                 GL_UNSIGNED_BYTE,
                 data);
    return (glGetError() == GL_NO_ERROR);
}

// ============================================================
// [链路-6 路径B] processOfflinePackedToRgb888Dmabuf()
// 调用方：ScreenshotTestManager::loadAndProcess()
// ============================================================
// 职责：将文件中读取的 packedData 上传到 GPU 纹理，执行格式转换 shader，
//        结果写入 output dma-buf（m_outputFd）。
//
// 支持的格式与上传策略：
//   RGB_8  → uploadCpuTexture(GL_RGB,   w×h×3B)  → mode=1
//   RGB_10 → uploadCpuTexture(GL_RGBA,  w×h×4B)  → mode=5（每像素4字节打包3个10bit）
//   RGB_12 → 解交织为 low4（RGBA）+ high1（LUMINANCE）两张纹理 → mode=6
//   YUV422 → Y(w×h) + U(w/2×h) + V(w/2×h) 三个平面 → mode=2
//   YUV420 → Y(w×h) + U(w/2×h/2) + V(w/2×h/2) 三个平面 → mode=3
//   YUV444 → Y(w×h) + U(w×h) + V(w×h) 三个平面 → mode=4
//   高位深（10/12bit）使用 GL_LUMINANCE_ALPHA 上传（lo在.r, hi在.a，shader重组）
//
// 完成后缓存 draw call 参数到 m_cached*，供 renderFromCachedTextures() 重复使用
bool GpuShaderProcessor::processOfflinePackedToRgb888Dmabuf(const QByteArray &packedData,
                                                             const QString &format,
                                                             int sourceWidth,
                                                             int sourceHeight)
{
    if (!m_ready || packedData.isEmpty() || sourceWidth <= 0 || sourceHeight <= 0) {
        return false;
    }

    // ── 解析格式字符串 ──────────────────────────────────────────
    const bool isRgb8  = (format == "RGB_8");
    const bool isRgb10 = (format == "RGB_10");
    const bool isRgb12 = (format == "RGB_12");
    const bool is420   = format.startsWith("YUV420");
    const bool is422   = format.startsWith("YUV422");
    const bool is444   = format.startsWith("YUV444");
    const bool is8Bit  = format.endsWith("_8");
    const bool is10Bit = format.endsWith("_10");
    const bool is12Bit = format.endsWith("_12");
    if (!isRgb8 && !isRgb10 && !isRgb12 && !is420 && !is422 && !is444) {
        return false;
    }
    if (!isRgb8 && !isRgb10 && !isRgb12 && !is8Bit && !is10Bit && !is12Bit) {
        return false;
    }

    if (eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext) != EGL_TRUE) {
        return false;
    }

    int mode = 0;
    int uvWidth  = sourceWidth;
    int uvHeight = sourceHeight;
    int bytesPerSample = is8Bit ? 1 : 2;         // 高位深每采样 2 字节（lo+hi）
    float maxValue = is10Bit ? 1023.0f : (is12Bit ? 4095.0f : 255.0f);

    const uint8_t *base   = reinterpret_cast<const uint8_t *>(packedData.constData());
    const uint8_t *yPlane = nullptr;
    const uint8_t *uPlane = nullptr;
    const uint8_t *vPlane = nullptr;

    if (isRgb8) {
        // ── RGB8：直接上传 GL_RGB 纹理，shader mode=1 直通输出 ──
        const std::size_t rgbBytes = static_cast<std::size_t>(sourceWidth) * static_cast<std::size_t>(sourceHeight) * 3u;
        if (packedData.size() < static_cast<int>(rgbBytes)) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }
        mode = 1;
        if (!uploadCpuTexture(m_offlineRgbTextureId, sourceWidth, sourceHeight, GL_RGB, base)) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }
    } else if (isRgb10) {
        // ── RGB10：每像素4字节（RGBA），shader mode=5 解包3个10bit通道 ──
        const std::size_t rgbBytes = static_cast<std::size_t>(sourceWidth) * static_cast<std::size_t>(sourceHeight) * 4u;
        if (packedData.size() < static_cast<int>(rgbBytes)) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }
        mode = 5;
        if (!uploadCpuTexture(m_offlineRgbTextureId, sourceWidth, sourceHeight, GL_RGBA, base)) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }
    } else if (isRgb12) {
        // ── RGB12：每像素5字节，拆分为 low4（RGBA×4B）+ high1（L×1B）两张纹理 ──
        // shader mode=6 使用双纹理解包3个12bit通道
        const std::size_t pixelCount = static_cast<std::size_t>(sourceWidth) * static_cast<std::size_t>(sourceHeight);
        const std::size_t rgbBytes = pixelCount * 5u;
        if (packedData.size() < static_cast<int>(rgbBytes)) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }
        mode = 6;

        // 解交织：把每5字节 [b0 b1 b2 b3 highByte] 分离成两个连续数组
        QByteArray low4(static_cast<int>(pixelCount * 4u), 0);
        QByteArray high1(static_cast<int>(pixelCount), 0);
        const uint8_t *src   = base;
        uint8_t *low4Dst  = reinterpret_cast<uint8_t *>(low4.data());
        uint8_t *high1Dst = reinterpret_cast<uint8_t *>(high1.data());
        for (std::size_t i = 0; i < pixelCount; ++i) {
            const std::size_t s = i * 5u;
            const std::size_t d = i * 4u;
            low4Dst[d + 0] = src[s + 0];
            low4Dst[d + 1] = src[s + 1];
            low4Dst[d + 2] = src[s + 2];
            low4Dst[d + 3] = src[s + 3];
            high1Dst[i]    = src[s + 4];  // 高位字节单独存，shader 从 uYTex 读取
        }

        if (!uploadCpuTexture(m_offlineRgbTextureId, sourceWidth, sourceHeight, GL_RGBA, low4.constData()) ||
            !uploadCpuTexture(m_offlineYTextureId,   sourceWidth, sourceHeight, GL_LUMINANCE, high1.constData())) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }
    } else {
        // ── YUV路径：解析平面布局，确定 mode 和 UV 尺寸 ──────────
        if (is422) {
            mode = 2;
            uvWidth = sourceWidth / 2;   // 4:2:2：U/V 水平 /2
        } else if (is420) {
            mode = 3;
            uvWidth  = sourceWidth  / 2; // 4:2:0：U/V 水平+垂直各 /2
            uvHeight = sourceHeight / 2;
        } else {
            mode = 4;                    // 4:4:4：无降采样
        }

        // 计算各平面字节数并检验文件大小
        const std::size_t ySamples  = static_cast<std::size_t>(sourceWidth)  * static_cast<std::size_t>(sourceHeight);
        const std::size_t uvSamples = static_cast<std::size_t>(uvWidth)      * static_cast<std::size_t>(uvHeight);
        const std::size_t yBytes    = ySamples  * static_cast<std::size_t>(bytesPerSample);
        const std::size_t uvBytes   = uvSamples * static_cast<std::size_t>(bytesPerSample);
        const std::size_t expected  = yBytes + uvBytes * 2u;
        if (packedData.size() < static_cast<int>(expected)) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }

        // planar 排列：Y plane → U plane → V plane（连续存储）
        yPlane = base;
        uPlane = yPlane + yBytes;
        vPlane = uPlane + uvBytes;

        // 8bit → GL_LUMINANCE（.r），高位深 → GL_LUMINANCE_ALPHA（.r=lo, .a=hi），
        // shader 用 readYuvSample() 重组
        const GLenum planeFormat = is8Bit ? GL_LUMINANCE : GL_LUMINANCE_ALPHA;
        if (!uploadCpuTexture(m_offlineYTextureId, sourceWidth,  sourceHeight, planeFormat, yPlane) ||
            !uploadCpuTexture(m_offlineUTextureId, uvWidth,      uvHeight,     planeFormat, uPlane) ||
            !uploadCpuTexture(m_offlineVTextureId, uvWidth,      uvHeight,     planeFormat, vPlane)) {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }
    }

    // ── 设置 FBO + 缓存 draw call 参数 ────────────────────────
    glBindFramebuffer(GL_FRAMEBUFFER, m_fboId);
    glViewport(0, 0, m_width, m_height);

    // 缓存状态，供 renderFromCachedTextures() 重复调用（benchmark 路径）
    m_cachedMode     = mode;
    m_cachedSourceW  = sourceWidth;
    m_cachedSourceH  = sourceHeight;
    m_cachedUvW      = uvWidth;
    m_cachedUvH      = uvHeight;
    m_cachedHighBit  = is8Bit ? 0 : 1;
    m_cachedMaxValue = maxValue;

    glDisable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(m_programId);

    // ── 设置 uniform 变量 ───────────────────────────────────────
    glUniform1i(glGetUniformLocation(m_programId, "uMode"),    mode);
    glUniform1i(glGetUniformLocation(m_programId, "uHighBit"), is8Bit ? 0 : 1);
    glUniform1f(glGetUniformLocation(m_programId, "uMaxValue"), maxValue);
    glUniform2f(glGetUniformLocation(m_programId, "uSourceSize"),
                static_cast<float>(sourceWidth), static_cast<float>(sourceHeight));
    glUniform2f(glGetUniformLocation(m_programId, "uUvSize"),
                static_cast<float>(uvWidth), static_cast<float>(uvHeight));

    // ── 绑定各纹理到对应 texture unit ──────────────────────────
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_inputTextureId);      // uTex  (BGR888 路径备用)
    glUniform1i(glGetUniformLocation(m_programId, "uTex"), 0);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_offlineYTextureId);   // uYTex (Y 平面 / RGB12高位)
    glUniform1i(glGetUniformLocation(m_programId, "uYTex"), 1);

    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_offlineUTextureId);   // uUTex (U 平面)
    glUniform1i(glGetUniformLocation(m_programId, "uUTex"), 2);

    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_offlineVTextureId);   // uVTex (V 平面)
    glUniform1i(glGetUniformLocation(m_programId, "uVTex"), 3);

    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, m_offlineRgbTextureId); // uRgbTex (RGB 打包纹理)
    glUniform1i(glGetUniformLocation(m_programId, "uRgbTex"), 4);

    // ── 全屏四边形 draw call ───────────────────────────────────
    static const GLfloat vertices[] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f
    };
    static const GLfloat texCoords[] = {
        0.0f, 0.0f,
        1.0f, 0.0f,
        0.0f, 1.0f,
        1.0f, 1.0f
    };

    const GLint posLoc = glGetAttribLocation(m_programId, "aPos");
    const GLint texLoc = glGetAttribLocation(m_programId, "aTex");
    glEnableVertexAttribArray(static_cast<GLuint>(posLoc));
    glEnableVertexAttribArray(static_cast<GLuint>(texLoc));
    glVertexAttribPointer(static_cast<GLuint>(posLoc), 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glVertexAttribPointer(static_cast<GLuint>(texLoc), 2, GL_FLOAT, GL_FALSE, 0, texCoords);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);  // 触发 fragment shader → 格式转换 → 写入 output dma-buf
    glDisableVertexAttribArray(static_cast<GLuint>(posLoc));
    glDisableVertexAttribArray(static_cast<GLuint>(texLoc));

    glFinish();  // 等待 GPU 完成，确保 output dma-buf 内容已完整写入

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return (glGetError() == GL_NO_ERROR);
    // → 完成后 ScreenshotTestManager 发出 gpuFrameReady 信号 → [链路-8]
}

// ============================================================
// [链路-7] renderFromCachedTextures()
// 调用方：ScreenshotTestManager::onBenchmarkTick()
// ============================================================
// 职责：复用已上传的 GPU 纹理，不重新传 CPU 数据，仅重复执行 draw call。
// 用于 Benchmark：先调用 processOfflinePackedToRgb888Dmabuf() 做一次完整处理，
// 后续每帧仅调此函数，测量纯 GPU shader 吞吐量（排除 CPU→GPU 上传时间）。
bool GpuShaderProcessor::renderFromCachedTextures()
{
    if (!m_ready || m_cachedMode < 0) return false;

    if (eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext) != EGL_TRUE)
        return false;

    glBindFramebuffer(GL_FRAMEBUFFER, m_fboId);
    glViewport(0, 0, m_width, m_height);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(m_programId);

    // 使用缓存的 uniform 值（上次 processOfflinePackedToRgb888Dmabuf 写入）
    glUniform1i(glGetUniformLocation(m_programId, "uMode"),       m_cachedMode);
    glUniform1i(glGetUniformLocation(m_programId, "uHighBit"),    m_cachedHighBit);
    glUniform1f(glGetUniformLocation(m_programId, "uMaxValue"),   m_cachedMaxValue);
    glUniform2f(glGetUniformLocation(m_programId, "uSourceSize"),
                static_cast<float>(m_cachedSourceW), static_cast<float>(m_cachedSourceH));
    glUniform2f(glGetUniformLocation(m_programId, "uUvSize"),
                static_cast<float>(m_cachedUvW), static_cast<float>(m_cachedUvH));

    // 绑定纹理（数据未变，仅重新绑定）
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_inputTextureId);
    glUniform1i(glGetUniformLocation(m_programId, "uTex"), 0);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_offlineYTextureId);
    glUniform1i(glGetUniformLocation(m_programId, "uYTex"), 1);

    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_offlineUTextureId);
    glUniform1i(glGetUniformLocation(m_programId, "uUTex"), 2);

    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_offlineVTextureId);
    glUniform1i(glGetUniformLocation(m_programId, "uVTex"), 3);

    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, m_offlineRgbTextureId);
    glUniform1i(glGetUniformLocation(m_programId, "uRgbTex"), 4);

    static const GLfloat vertices[] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f
    };
    static const GLfloat texCoords[] = {
        0.0f, 0.0f,
        1.0f, 0.0f,
        0.0f, 1.0f,
        1.0f, 1.0f
    };

    const GLint posLoc = glGetAttribLocation(m_programId, "aPos");
    const GLint texLoc = glGetAttribLocation(m_programId, "aTex");
    glEnableVertexAttribArray(static_cast<GLuint>(posLoc));
    glEnableVertexAttribArray(static_cast<GLuint>(texLoc));
    glVertexAttribPointer(static_cast<GLuint>(posLoc), 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glVertexAttribPointer(static_cast<GLuint>(texLoc), 2, GL_FLOAT, GL_FALSE, 0, texCoords);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(static_cast<GLuint>(posLoc));
    glDisableVertexAttribArray(static_cast<GLuint>(texLoc));

    glFinish();

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return (glGetError() == GL_NO_ERROR);
}

// ── 分配 dma-buf ────────────────────────────────────────────
// 依次尝试 kDmaHeapCandidates 列表中的设备节点：
//   1. open() 打开 dma_heap 设备
//   2. DMA_HEAP_IOCTL_ALLOC：向内核申请指定大小的连续内存
//   3. close() 关闭 heap fd（内存由 allocData.fd 引用计数管理）
//   4. mmap() 将 dma-buf 映射到进程虚拟地址空间（PROT_READ|WRITE, MAP_SHARED）
bool GpuShaderProcessor::allocateDmaBuffer(std::size_t size, int &fd, void *&mapped, const char *&heapPathUsed)
{
    fd = -1;
    mapped = nullptr;
    heapPathUsed = nullptr;

    int heapFd = -1;
    for (const char *heapPath : kDmaHeapCandidates) {
        heapFd = ::open(heapPath, O_RDWR | O_CLOEXEC);
        if (heapFd >= 0) {
            heapPathUsed = heapPath;
            break;
        }
    }

    if (heapFd < 0) {
        qWarning() << "[GpuShaderProcessor] cannot open dma-heap device, errno=" << errno;
        return false;
    }

    dma_heap_allocation_data allocData = {};
    allocData.len      = static_cast<__u64>(size);
    allocData.fd_flags = O_RDWR | O_CLOEXEC;  // 新 dma-buf fd 的 flags
    allocData.heap_flags = 0;

    if (::ioctl(heapFd, DMA_HEAP_IOCTL_ALLOC, &allocData) < 0) {
        qWarning() << "[GpuShaderProcessor] DMA_HEAP_IOCTL_ALLOC failed, errno=" << errno;
        ::close(heapFd);
        return false;
    }
    ::close(heapFd);  // heap 设备 fd 不再需要

    fd = allocData.fd;  // dma-buf fd（可跨进程/跨设备共享）
    mapped = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        qWarning() << "[GpuShaderProcessor] mmap dma-buf failed, errno=" << errno;
        mapped = nullptr;
        ::close(fd);
        fd = -1;
        return false;
    }

    return true;
}

// ── 释放 dma-buf ────────────────────────────────────────────
void GpuShaderProcessor::releaseDmaBuffer(int &fd, void *&mapped, std::size_t &size)
{
    if (mapped != nullptr && size > 0) {
        ::munmap(mapped, size);
    }
    mapped = nullptr;
    size = 0;

    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

// ── 销毁所有 EGL/GL 资源及 dma-buf ─────────────────────────
void GpuShaderProcessor::releaseHandles()
{
    // 先激活上下文才能调用 GL/EGL 销毁函数
    if (m_eglDisplay != EGL_NO_DISPLAY &&
        m_eglSurface != EGL_NO_SURFACE &&
        m_eglContext != EGL_NO_CONTEXT) {
        eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext);
    }

    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHRFn =
        reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));

    if (m_inputEglImage != EGL_NO_IMAGE_KHR && eglDestroyImageKHRFn && m_eglDisplay != EGL_NO_DISPLAY) {
        eglDestroyImageKHRFn(m_eglDisplay, m_inputEglImage);
        m_inputEglImage = EGL_NO_IMAGE_KHR;
    }

    if (m_outputEglImage != EGL_NO_IMAGE_KHR && eglDestroyImageKHRFn && m_eglDisplay != EGL_NO_DISPLAY) {
        eglDestroyImageKHRFn(m_eglDisplay, m_outputEglImage);
        m_outputEglImage = EGL_NO_IMAGE_KHR;
    }

    // 销毁所有 GL 纹理
    if (m_inputTextureId   != 0) { glDeleteTextures(1, &m_inputTextureId);        m_inputTextureId   = 0; }
    if (m_outputTextureId  != 0) { glDeleteTextures(1, &m_outputTextureId);       m_outputTextureId  = 0; }
    if (m_offlineYTextureId   != 0) { glDeleteTextures(1, &m_offlineYTextureId);  m_offlineYTextureId   = 0; }
    if (m_offlineUTextureId   != 0) { glDeleteTextures(1, &m_offlineUTextureId);  m_offlineUTextureId   = 0; }
    if (m_offlineVTextureId   != 0) { glDeleteTextures(1, &m_offlineVTextureId);  m_offlineVTextureId   = 0; }
    if (m_offlineRgbTextureId != 0) { glDeleteTextures(1, &m_offlineRgbTextureId);m_offlineRgbTextureId = 0; }

    if (m_fboId              != 0) { glDeleteFramebuffers(1, &m_fboId);           m_fboId        = 0; }
    if (m_colorRenderbufferId != 0) { glDeleteRenderbuffers(1, &m_colorRenderbufferId); m_colorRenderbufferId = 0; }
    if (m_programId          != 0) { glDeleteProgram(m_programId);                m_programId    = 0; }
    if (m_vertexShaderId     != 0) { glDeleteShader(m_vertexShaderId);            m_vertexShaderId   = 0; }
    if (m_fragmentShaderId   != 0) { glDeleteShader(m_fragmentShaderId);          m_fragmentShaderId = 0; }

    // 销毁 EGL 上下文和 surface
    if (m_eglDisplay != EGL_NO_DISPLAY) {
        eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    if (m_eglContext != EGL_NO_CONTEXT) {
        eglDestroyContext(m_eglDisplay, m_eglContext);
        m_eglContext = EGL_NO_CONTEXT;
    }
    if (m_eglSurface != EGL_NO_SURFACE) {
        eglDestroySurface(m_eglDisplay, m_eglSurface);
        m_eglSurface = EGL_NO_SURFACE;
    }
    if (m_eglDisplay != EGL_NO_DISPLAY) {
        eglTerminate(m_eglDisplay);
        m_eglDisplay = EGL_NO_DISPLAY;
    }

    // 释放两块 dma-buf 的 mmap 和 fd
    releaseDmaBuffer(m_inputFd,  m_inputMapped,  m_inputMappedSize);
    releaseDmaBuffer(m_outputFd, m_outputMapped, m_outputMappedSize);
    m_outputStrideBytes = 0;

    m_eglConfig = nullptr;
    m_ready = false;
}
