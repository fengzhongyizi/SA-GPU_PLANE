#include "VideoDmabufItem.h"
#include "ScreenshotTestManager.h"

#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QSGTexture>
#include <QDebug>
#include <QMetaObject>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm/drm_fourcc.h>

// ============================================================
// 匿名命名空间：EGL 扩展函数指针（延迟初始化，首次使用时获取）
// ============================================================
// 使用 eglGetProcAddress() 动态获取 KHR 扩展函数，
// 避免直接链接而产生的符号依赖问题
namespace {
PFNEGLCREATEIMAGEKHRPROC getEglCreateImageKhr()
{
    // eglCreateImageKHR：将外部缓冲区（此处为 dma-buf）导入为 EGLImage
    static auto fn = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    return fn;
}

PFNEGLDESTROYIMAGEKHRPROC getEglDestroyImageKhr()
{
    // eglDestroyImageKHR：释放 EGLImage 对象
    static auto fn = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    return fn;
}

PFNGLEGLIMAGETARGETTEXTURE2DOESPROC getGlEglImageTargetTexture2DOes()
{
    // glEGLImageTargetTexture2DOES：将 EGLImage 绑定为当前的 GL_TEXTURE_2D，
    // 使 shader 可以直接采样 dma-buf 的内容（零拷贝）
    static auto fn = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    return fn;
}
} // namespace

// ============================================================
// 构造 / 析构
// ============================================================
VideoDmabufItem::VideoDmabufItem(QQuickItem *parent)
    : QQuickItem(parent)
    , m_videoManager(nullptr)
    , m_observedFrameSerial(0)
    , m_dmabufFd(-1)
    , m_dmabufWidth(0)
    , m_dmabufHeight(0)
    , m_dmabufStride(0)
    , m_glTextureId(0)
    , m_eglImage(nullptr)
    , m_sgTexture(nullptr)
{
    // 声明此 Item 有内容需要绘制，Qt Quick 才会调用 updatePaintNode()
    setFlag(ItemHasContents, true);
}

VideoDmabufItem::~VideoDmabufItem()
{
    releaseDmabufTexture();
}

// ============================================================
// videoManager 属性
// ============================================================
QObject *VideoDmabufItem::videoManager() const
{
    return m_videoManager;
}

// 当 QML 设置 videoManager: ScreenshotManager 时调用
void VideoDmabufItem::setVideoManager(QObject *manager)
{
    if (m_videoManager == manager) return;

    if (m_videoManager) {
        // 断开旧 manager 的所有信号连接
        disconnect(m_videoManager, nullptr, this, nullptr);
    }

    m_videoManager = manager;
    // 重新连接新 manager 的 gpuFrameReady 信号，并初始化 dma-buf 参数
    reconnectVideoManager();
    emit videoManagerChanged();
    update();  // 请求首次渲染
}

// 连接信号并从 manager 读取初始 dma-buf 参数
void VideoDmabufItem::reconnectVideoManager()
{
    if (!m_videoManager) return;

    if (auto *mgr = qobject_cast<ScreenshotTestManager *>(m_videoManager)) {
        // 初始化 dma-buf 参数（此时 GPU 可能尚未 initialize，fd 可能为 -1）
        m_dmabufFd     = mgr->gpuOutputDmabufFd();
        m_dmabufWidth  = mgr->gpuOutputWidth();
        m_dmabufHeight = mgr->gpuOutputHeight();
        m_dmabufStride = mgr->gpuOutputStrideBytes();
    }

    // 通知 manager SceneGraph 已就绪（可选，用于 manager 侧的状态管理）
    QMetaObject::invokeMethod(m_videoManager,
                              "setSceneGraphDmabufActive",
                              Qt::DirectConnection,
                              Q_ARG(bool, true));

    // 连接 gpuFrameReady 信号 → [链路-8] onGpuFrameReady()
    // QueuedConnection：信号在主线程发出，槽在主线程执行（安全跨事件循环）
    connect(m_videoManager,
            SIGNAL(gpuFrameReady()),
            this,
            SLOT(onGpuFrameReady()),
            Qt::QueuedConnection);
}

// ============================================================
// [链路-9] EGL / GL texture 管理
// ============================================================

// 确保 EGLImage 和 GL texture 已就绪（在 Qt Quick 渲染线程中调用）
// 流程：
//   1. 通过 eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) 导入 output dma-buf fd
//   2. glGenTextures 创建空 GL 纹理
//   3. glEGLImageTargetTexture2DOES 将 EGLImage 绑定到该纹理
//      → 纹理内存与 dma-buf 共享，GPU shader 写入 dma-buf 等效于写入纹理
// 注意：此函数必须在值得信赖的 EGL 上下文中调用（Qt Quick 渲染线程保证）
bool VideoDmabufItem::ensureDmabufTextureReady()
{
    // 已创建则直接复用（dma-buf fd 不变时无需重建）
    if (m_glTextureId != 0 && m_eglImage != nullptr) return true;

    if (m_dmabufFd < 0 || m_dmabufWidth <= 0 || m_dmabufHeight <= 0 || m_dmabufStride <= 0) {
        return false;  // dma-buf 参数尚未就绪（GPU 还未 initialize）
    }

    const auto eglCreateImageKhr       = getEglCreateImageKhr();
    const auto glEglImageTargetTexture = getGlEglImageTargetTexture2DOes();
    if (!eglCreateImageKhr || !glEglImageTargetTexture) {
        qWarning() << "[VideoDmabufItem] missing EGL/GLES extension entry points";
        return false;
    }

    EGLDisplay eglDisplay = eglGetCurrentDisplay();
    if (eglDisplay == EGL_NO_DISPLAY) return false;

    // 步骤1：把 dma-buf fd 导入为 EGLImage
    // EGL_LINUX_DMA_BUF_EXT：Linux dmabuf 导入扩展
    // 指定 DRM_FORMAT_RGB888（与 GpuShaderProcessor output 格式一致）
    const EGLint attrs[] = {
        EGL_WIDTH,                  m_dmabufWidth,
        EGL_HEIGHT,                 m_dmabufHeight,
        EGL_LINUX_DRM_FOURCC_EXT,   DRM_FORMAT_RGB888,
        EGL_DMA_BUF_PLANE0_FD_EXT,     m_dmabufFd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT,  m_dmabufStride,
        EGL_NONE
    };

    EGLImageKHR eglImage = eglCreateImageKhr(eglDisplay,
                                              EGL_NO_CONTEXT,
                                              EGL_LINUX_DMA_BUF_EXT,
                                              nullptr,
                                              attrs);
    if (eglImage == EGL_NO_IMAGE_KHR) {
        qWarning() << "[VideoDmabufItem] eglCreateImageKHR(dmabuf) failed";
        return false;
    }

    // 步骤2：创建 GL 纹理
    GLuint textureId = 0;
    glGenTextures(1, &textureId);
    if (textureId == 0) {
        const auto eglDestroyImageKhr = getEglDestroyImageKhr();
        if (eglDestroyImageKhr) eglDestroyImageKhr(eglDisplay, eglImage);
        return false;
    }

    // 步骤3：将 EGLImage 绑定为 GL_TEXTURE_2D
    // 之后对此纹理的采样等效于直接访问 dma-buf 内存（零拷贝）
    glBindTexture(GL_TEXTURE_2D, textureId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glEglImageTargetTexture(GL_TEXTURE_2D, eglImage);  // OES 扩展：EGLImage → texture storage
    glBindTexture(GL_TEXTURE_2D, 0);

    m_glTextureId = textureId;
    m_eglImage    = eglImage;
    return true;
}

// 销毁 EGLImage + GL texture + QSGTexture
// 注意：glDeleteTextures 需要在 EGL 上下文有效时调用，
//       因此检查 eglGetCurrentContext()
void VideoDmabufItem::releaseDmabufTexture()
{
    // QSGTexture 不持有 GL 资源（setOwnsTexture(false)），直接 delete 即可
    if (m_sgTexture) {
        delete m_sgTexture;
        m_sgTexture = nullptr;
    }

    if (eglGetCurrentContext() == EGL_NO_CONTEXT) return;

    if (m_glTextureId != 0) {
        GLuint id = m_glTextureId;
        glDeleteTextures(1, &id);
        m_glTextureId = 0;
    }

    if (m_eglImage) {
        const auto eglDestroyImageKhr = getEglDestroyImageKhr();
        EGLDisplay eglDisplay = eglGetCurrentDisplay();
        if (eglDestroyImageKhr && eglDisplay != EGL_NO_DISPLAY) {
            eglDestroyImageKhr(eglDisplay, reinterpret_cast<EGLImageKHR>(m_eglImage));
        }
        m_eglImage = nullptr;
    }
}

// ============================================================
// [链路-8] onGpuFrameReady()
// 调用方：ScreenshotTestManager::gpuFrameReady 信号（QueuedConnection）
// 运行线程：Qt 主线程（GUI 线程）
// ============================================================
// 每次 GPU 格式转换完成后，ScreenshotTestManager 发出 gpuFrameReady 信号，
// 此槽函数检查 dma-buf 参数是否变化（切换格式时可能变化），
// 若有变化则释放旧 EGLImage/GL texture，让 ensureDmabufTextureReady 重建。
// 最后递增帧序号并调用 update()，触发 Qt Quick 渲染线程调用 updatePaintNode()。
void VideoDmabufItem::onGpuFrameReady()
{
    if (auto *mgr = qobject_cast<ScreenshotTestManager *>(m_videoManager)) {
        const int newFd     = mgr->gpuOutputDmabufFd();
        const int newStride = mgr->gpuOutputStrideBytes();
        if (newFd != m_dmabufFd || newStride != m_dmabufStride) {
            // dma-buf fd 或 stride 发生变化（切换格式后 GPU 重新分配了缓冲区）
            // 必须重建 EGLImage 和 GL texture，否则渲染的是旧帧内容
            releaseDmabufTexture();
            m_dmabufFd     = newFd;
            m_dmabufWidth  = mgr->gpuOutputWidth();
            m_dmabufHeight = mgr->gpuOutputHeight();
            m_dmabufStride = newStride;
        }
    }
    // 递增帧序号：QML 中 videoDmabufItem.observedFrameSerial === 0 时显示 Loading 占位
    ++m_observedFrameSerial;
    emit observedFrameSerialChanged();

    // 请求 Qt Quick 重绘，触发 updatePaintNode() → [链路-9]
    update();
}

// ============================================================
// [链路-9] updatePaintNode()
// 运行线程：Qt Quick 渲染线程
// ============================================================
// Qt Quick 在渲染每帧时调用此函数更新场景图节点树：
//   1. ensureDmabufTextureReady()：创建/复用 EGLImage + GL texture
//   2. 创建/复用 QSGSimpleTextureNode（内部持有 QSGTexture）
//   3. 设置节点的矩形区域（boundingRect）和纹理
//   4. 返回更新后的场景图节点，Qt Quick 渲染器负责实际绘制
//
// 为什么用 QSGSimpleTextureNode：
//   最简单的纹理节点类型，直接把一张纹理拉伸填充到指定矩形，
//   适合全屏显示视频帧的场景
QSGNode *VideoDmabufItem::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    // 若 dma-buf 还未准备好（GPU 尚未 initialize），不创建节点
    // 避免使用空纹理的 QSGSimpleTextureNode 导致崩溃
    if (!ensureDmabufTextureReady() || !window()) {
        delete oldNode;
        return nullptr;
    }

    QSGSimpleTextureNode *node = static_cast<QSGSimpleTextureNode *>(oldNode);
    if (!node) {
        node = new QSGSimpleTextureNode();
    }

    // 填充到 Item 的完整边界矩形（VideoDisplay.qml 中 anchors.fill: parent）
    node->setRect(boundingRect());

    if (!m_sgTexture) {
        // 首次创建：将 GL texture id 包装为 Qt SceneGraph 纹理
        // TextureHasAlphaChannel：告知合成器该纹理有 alpha 通道（实际 RGB888 无 alpha，此标志为兜底）
        m_sgTexture = window()->createTextureFromId(
            static_cast<int>(m_glTextureId),
            QSize(m_dmabufWidth, m_dmabufHeight),
            QQuickWindow::TextureHasAlphaChannel);
        if (m_sgTexture) {
            m_sgTexture->setFiltering(QSGTexture::Linear);
        }
    }
    if (m_sgTexture) {
        node->setTexture(m_sgTexture);
        // setOwnsTexture(false)：由 VideoDmabufItem 手动管理纹理生命周期，
        // 避免 QSGSimpleTextureNode 析构时 delete 同一纹理对象两次
        node->setOwnsTexture(false);
    } else {
        delete node;
        return nullptr;
    }

    return node;
    // Qt Quick 渲染器接管 node，在 GPU 上完成最终渲染 → [链路-10]
}
