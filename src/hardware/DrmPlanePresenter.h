#pragma once

// ============================================================
// （备用路径）DrmPlanePresenter
// ============================================================
// 职责：绕过 Qt Quick SceneGraph，直接通过 Linux DRM（KMS）API
//       将 GPU 输出的 dma-buf 帧显示到显示器硬件平面（Overlay Plane）。
//
// 与主路径的关系：
//   主路径：GpuShaderProcessor → dma-buf → VideoDmabufItem（EGLImage）→ Qt Quick SceneGraph
//   备用路径：GpuShaderProcessor → dma-buf → DrmPlanePresenter → DRM Overlay Plane → 显示器
//
//   备用路径完全绕过合成器，延迟更低，但需要独占显示平面权限，
//   当前项目主要使用主路径（Qt Quick），DrmPlanePresenter 保留供硬件直显场景使用。
//
// DRM/KMS 概念说明：
//   Connector  — 物理显示器接口（HDMI/DP 等），代表一个显示输出
//   CRTC       — 显示控制器，负责扫描输出并生成同步信号
//   Plane      — 硬件图层（Primary/Overlay/Cursor），可独立设置显示内容
//   Framebuffer— 向内核注册的显存缓冲区对象（通过 drmModeAddFB2 注册 dma-buf）
//   GEM Handle — KMS 内核对象句柄，通过 drmPrimeFDToHandle 从 dma-buf fd 获取
//
// 使用流程：
//   1. initialize(displayWidth, displayHeight)
//        → 打开 /dev/dri/card*
//        → selectDisplayPipe()：找到已连接显示器对应的 connector/CRTC
//        → selectPlaneForRgb888()：选支持 RGB888 格式的 Overlay/Primary Plane
//        → promotePlaneZpos()：尝试把该 Plane 的 z-order 调到最高，避免被遮挡
//   2. presentRgb888Dmabuf(fd, w, h, stride, shiftX)
//        → importDmabufAsFb()：drmPrimeFDToHandle → drmModeAddFB2 注册为 FB
//        → drmModeSetPlane()：把 FB 提交到 Plane，硬件扫描输出到显示器
//   3. disablePlane() / ~DrmPlanePresenter() → 关闭平面，释放资源
// ============================================================

#include <cstdint>
#include <vector>

class DrmPlanePresenter
{
public:
    DrmPlanePresenter();
    ~DrmPlanePresenter();

    // 初始化：打开 DRM 设备，选择显示管线（connector/CRTC/plane）
    // displayWidth/Height：显示器的实际分辨率（用于 drmModeSetPlane 的目标矩形）
    bool initialize(int displayWidth, int displayHeight);

    // 将 dma-buf 帧提交到 DRM Overlay Plane 显示
    // shiftUpPixels：水平偏移量（将图像向右移动 N 像素，用于多屏或偏移显示）
    bool presentRgb888Dmabuf(int dmabufFd,
                             int width,
                             int height,
                             int strideBytes,
                             int shiftUpPixels = 0);

    // 关闭 Plane（提交空 FB），通常在退出前调用
    void disablePlane();

    bool isReady() const { return m_ready; }

private:
    // 已注册的 DRM FB 缓存条目（避免对同一 dma-buf 重复 importDmabufAsFb）
    struct ImportedFb {
        int      dmabufFd;    // dma-buf 文件描述符
        uint32_t gemHandle;   // GEM 内核对象句柄（通过 drmPrimeFDToHandle 获得）
        uint32_t fbId;        // DRM FB ID（通过 drmModeAddFB2 注册获得）
        int      width;
        int      height;
        int      strideBytes;
    };

    // 遍历 /dev/dri/card0~3，返回第一个可打开的 DRM 卡 fd
    int openDrmCard();

    // 找到已连接且有模式的 connector，获取其 encoder 和当前 CRTC ID
    bool selectDisplayPipe();

    // 在当前 CRTC 的所有 plane 中，选支持 RGB888 的 Overlay/Primary plane
    // 优先选 Overlay > Primary > Cursor，同优先级选 z-order 最高的
    bool selectPlaneForRgb888();

    // 将选中 plane 的 zpos 属性设为最大值，确保覆盖在 Primary plane 之上
    bool promotePlaneZpos();

    // 查询指定 plane 的 type 属性（Overlay=1 / Primary=2 / Cursor=3）
    uint64_t queryPlaneType(uint32_t planeId) const;

    // 查询指定 plane 的 zpos 属性（z-order，数值越大越靠前）
    uint64_t queryPlaneZpos(uint32_t planeId) const;

    // 在 m_crtcIds 列表中查找 crtcId 对应的索引（用于 possible_crtcs 位掩码）
    int findCrtcIndex(uint32_t crtcId) const;

    // 在 m_importedFbs 缓存中查找已注册的 FB（命中则直接复用，避免重复导入）
    ImportedFb *findImportedFb(int dmabufFd, int width, int height, int strideBytes);

    // 将 dma-buf 导入为 GEM + 注册为 DRM FB
    // drmPrimeFDToHandle：dma-buf fd → GEM handle
    // drmModeAddFB2：GEM handle + 格式 + 尺寸 → DRM FB ID
    ImportedFb *importDmabufAsFb(int dmabufFd, int width, int height, int strideBytes);

    // 释放所有注册的 DRM FB（drmModeRmFB + GEM close）
    void releaseImportedFbs();

    // 关闭 DRM fd，释放所有资源
    void releaseHandles();

    int      m_drmFd;          // DRM 卡文件描述符（/dev/dri/card*）
    uint32_t m_connectorId;    // 已连接显示器的 connector ID
    uint32_t m_crtcId;         // 当前活跃的 CRTC ID
    uint32_t m_planeId;        // 选中的 Overlay/Primary Plane ID
    int      m_displayWidth;   // 显示器宽度（像素）
    int      m_displayHeight;  // 显示器高度（像素）
    bool     m_ready;

    std::vector<uint32_t>  m_crtcIds;           // 所有 CRTC ID（用于 crtcIndex 计算）
    std::vector<ImportedFb> m_importedFbs;       // 已注册 FB 的缓存列表
    std::vector<uint32_t>  m_rejectedPlaneIds;   // 曾 SetPlane 失败的 plane（避免重试）
};
