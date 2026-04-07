#pragma once

// ============================================================
// [链路-8 / 链路-9]  VideoDmabufItem
// ============================================================
// 职责：Qt Quick 自定义 Item，将 GPU 输出的 dma-buf 帧
//       显示到 Qt Quick SceneGraph，实现零拷贝渲染。
//
// 工作原理：
//   [链路-8] 监听 ScreenshotTestManager::gpuFrameReady 信号
//            → onGpuFrameReady()：更新 dma-buf 参数，递增帧序号，调用 update()
//
//   [链路-9] Qt Quick 渲染线程调用 updatePaintNode()
//            → ensureDmabufTextureReady()：
//                 · eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT)：
//                   把 output dma-buf fd 导入为 EGLImage（与 Qt Quick 共享同一 EGL 上下文）
//                 · glGenTextures + glEGLImageTargetTexture2DOES：
//                   将 EGLImage 绑定为 GL_TEXTURE_2D
//                 · window()->createTextureFromId()：
//                   包装为 QSGTexture（Qt SceneGraph 纹理）
//            → 创建/更新 QSGSimpleTextureNode，提交到 SceneGraph 渲染树
//
// 重要线程说明：
//   - setVideoManager() / onGpuFrameReady()  ← 主线程（Qt GUI 线程）
//   - updatePaintNode() / ensureDmabufTextureReady()  ← Qt Quick 渲染线程
//   - GPU shader 执行（GpuShaderProcessor）  ← 主线程（独立 EGL 上下文）
//
// QML 用法：
//   VideoDmabufItem {
//       videoManager: ScreenshotManager   // 绑定到 ScreenshotTestManager 单例
//       anchors.fill: parent
//   }
// ============================================================

#include <QQuickItem>

class QSGTexture;

class VideoDmabufItem : public QQuickItem
{
    Q_OBJECT
    // videoManager：绑定到 ScreenshotTestManager，触发信号连接
    Q_PROPERTY(QObject* videoManager READ videoManager WRITE setVideoManager NOTIFY videoManagerChanged)
    // observedFrameSerial：每次收到 gpuFrameReady 后递增，QML 可用此判断画面是否已更新
    Q_PROPERTY(qulonglong observedFrameSerial READ observedFrameSerial NOTIFY observedFrameSerialChanged)

public:
    explicit VideoDmabufItem(QQuickItem *parent = nullptr);
    ~VideoDmabufItem() override;

    QObject* videoManager() const;
    void setVideoManager(QObject *manager);

    qulonglong observedFrameSerial() const { return m_observedFrameSerial; }

signals:
    void videoManagerChanged();
    void observedFrameSerialChanged();

protected:
    // [链路-9] 在 Qt Quick 渲染线程中调用，创建/更新 QSGSimpleTextureNode
    QSGNode* updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override;

private slots:
    // [链路-8] 收到 gpuFrameReady 信号：刷新 dma-buf 参数，递增序号，请求重绘
    void onGpuFrameReady();

private:
    // 重新连接 videoManager 的 gpuFrameReady 信号，并初始化 dma-buf 参数
    void reconnectVideoManager();

    // [链路-9] 确保 EGLImage 和 GL texture 已创建（首次或参数变化时重建）
    // 必须在 Qt Quick 渲染线程内调用（需要活跃的 EGL 上下文）
    bool ensureDmabufTextureReady();

    // 销毁 EGLImage、GL texture、QSGTexture（需在持有 EGL 上下文时调用）
    void releaseDmabufTexture();

    QObject      *m_videoManager;         // 持有 ScreenshotTestManager 的弱引用
    qulonglong    m_observedFrameSerial;   // 帧序号，QML 用于检测画面更新

    // ── dma-buf 参数（从 ScreenshotTestManager 复制）────────────
    int           m_dmabufFd;     // output dma-buf 文件描述符
    int           m_dmabufWidth;  // 宽度（像素）
    int           m_dmabufHeight; // 高度（像素）
    int           m_dmabufStride; // 行字节数（= width * 3 for RGB888）

    // ── GL / EGL 资源（在 Qt Quick 渲染线程上创建）──────────────
    unsigned int  m_glTextureId;  // glGenTextures 生成的纹理 ID
    void         *m_eglImage;     // EGLImageKHR（存为 void* 避免头文件循环依赖）
    QSGTexture   *m_sgTexture;    // Qt SceneGraph 纹理包装（由 window()->createTextureFromId 创建）
};
