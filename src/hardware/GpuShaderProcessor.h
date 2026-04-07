#pragma once

// ============================================================
// [链路-3 / 链路-6 / 链路-7]  GpuShaderProcessor
// ============================================================
// 职责：使用 EGL + GLES2 在 GPU 上把各种格式的原始图像数据
//       转换为 RGB888，输出到一块 dma-buf（可零拷贝共享给显示/合成器）。
//
// 工作原理概述：
//   1. initialize()  — 建立独立的离屏 EGL 上下文（PBuffer surface），
//                      编译 GLSL shader program，
//                      通过 /dev/dma_heap 分配两块共享内存缓冲区（input / output），
//                      并将它们包装为 EGLImage → GL texture：
//                        · input  texture：格式 BGR888，供 processMappedBgr888 路径使用
//                        · output texture：格式 RGB888，绑定到 FBO 的颜色附件，shader 的输出写入此处
//
//   2. processOfflinePackedToRgb888Dmabuf()  — CPU→GPU 纹理上传 + Shader 执行
//        · 解析格式字符串（RGB_8/10/12、YUV420/422/444_8/10/12）
//        · 将原始图像字节上传到对应的 CPU 纹理（m_offlineYTex / UVTex / RgbTex）
//        · 绑定 FBO + 执行 drawArrays → Fragment Shader 完成色彩空间转换 → 结果存入 output dma-buf
//
//   3. renderFromCachedTextures()  — 仅重新执行 drawArrays，不上传CPU数据
//        · 供 Benchmark 连续重渲染，测量纯 GPU 吞吐量
//
// 数据流：
//   packedData (CPU)
//     → uploadCpuTexture() → GL 纹理（m_offlineYTex / UVTex / RgbTex 等）
//     → GLSL Fragment Shader（色彩空间转换）
//     → FBO 颜色附件（m_outputTextureId，背后绑定 output dma-buf 的 EGLImage）
//     → output dma-buf fd（m_outputFd）对外暴露，零拷贝传给 VideoDmabufItem
// ============================================================

#include <QByteArray>
#include <QString>
#include <cstddef>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

class GpuShaderProcessor
{
public:
    GpuShaderProcessor();
    ~GpuShaderProcessor();

    // [链路-3] 初始化：建EGL上下文、分配dma-buf、编译shader、创建FBO
    // width/height 为输出缓冲区的分辨率（通常为 3840×2160）
    bool initialize(int width, int height);

    // [链路-6] 用于内存映射路径：返回 input dma-buf 的 CPU 可写指针
    // 调用方将 BGR888 数据写入此地址后调用 processMappedBgr888ToRgb888Dmabuf()
    unsigned char *sourceMappedData();
    std::size_t    sourceMappedSize() const;

    // 返回 output dma-buf 的 CPU 可读指针（通常不需要，仅调试用）
    unsigned char *destinationMappedData();
    std::size_t    destinationMappedSize() const;

    // 对外暴露 output dma-buf 的 fd 和行字节数，供 VideoDmabufItem 零拷贝使用
    int destinationBufferFd()    const;
    int destinationStrideBytes() const;

    // [链路-6 路径A] 从 input dma-buf 读取已写入的 BGR888 数据，通过shader转为 RGB888
    bool processMappedBgr888ToRgb888Dmabuf();

    // [链路-6 路径B] 从外部 packedData 读取任意格式（RGB/YUV）数据，CPU上传纹理后执行转换
    // format：格式字符串，如 "YUV420_10" / "RGB_8" 等（来自文件名解析）
    bool processOfflinePackedToRgb888Dmabuf(const QByteArray &packedData,
                                            const QString &format,
                                            int sourceWidth,
                                            int sourceHeight);

    bool isReady() const { return m_ready; }

    // [链路-7] 纯GPU重渲染：复用已上传的纹理再次执行drawcall，不重新上传CPU数据
    // 须在 processOfflinePackedToRgb888Dmabuf() 成功调用一次之后才可使用
    bool renderFromCachedTextures();

private:
    // 编译 vertex + fragment shader 并链接为 GL program
    bool buildShaders();

    // 通过 /dev/dma_heap/* 分配指定大小的 dma-buf，并 mmap 到进程地址空间
    bool allocateDmaBuffer(std::size_t size, int &fd, void *&mapped, const char *&heapPathUsed);

    // 解除 mmap 并关闭 dma-buf fd
    void releaseDmaBuffer(int &fd, void *&mapped, std::size_t &size);

    // 将 CPU 内存中的像素数据上传到指定 GL 纹理（如果纹理 id==0 则自动创建）
    bool uploadCpuTexture(GLuint &textureId,
                          int width,
                          int height,
                          GLenum format,
                          const void *data);

    // 销毁所有 EGL/GL 资源及 dma-buf
    void releaseHandles();

    bool m_ready;
    int  m_width;   // output 分辨率宽
    int  m_height;  // output 分辨率高

    // ── EGL 资源 ──────────────────────────────────────────────
    EGLDisplay  m_eglDisplay;   // EGL 连接的显示设备（EGL_DEFAULT_DISPLAY）
    EGLContext  m_eglContext;   // GLES2 上下文（独立于 Qt Quick 的上下文）
    EGLSurface  m_eglSurface;   // 离屏 PBuffer surface（用于激活上下文，实际渲染到FBO）
    EGLConfig   m_eglConfig;    // EGL 配置（RGBA8888 + GLES2）

    // 两块 dma-buf 对应的 EGLImage（EGL_LINUX_DMA_BUF_EXT）
    EGLImageKHR m_inputEglImage;   // input dma-buf  包装（BGR888）
    EGLImageKHR m_outputEglImage;  // output dma-buf 包装（RGB888）

    // ── dma-buf 映射 ────────────────────────────────────────────
    void       *m_inputMapped;      // input dma-buf 的 mmap 地址
    void       *m_outputMapped;     // output dma-buf 的 mmap 地址
    std::size_t m_inputMappedSize;
    std::size_t m_outputMappedSize;
    int         m_inputFd;          // input dma-buf 文件描述符
    int         m_outputFd;         // output dma-buf 文件描述符（对外暴露给 VideoDmabufItem）
    int         m_outputStrideBytes; // output 行字节数 = width * 3

    // ── GLES2 资源 ──────────────────────────────────────────────
    unsigned int m_programId;           // 链接好的 GLSL program
    unsigned int m_vertexShaderId;      // 顶点着色器（画全屏四边形）
    unsigned int m_fragmentShaderId;    // 片元着色器（格式转换核心逻辑）
    unsigned int m_fboId;               // Framebuffer Object（离屏渲染目标）
    unsigned int m_colorRenderbufferId; // 备用颜色 renderbuffer（实际使用 texture 附件）

    // 与 dma-buf EGLImage 绑定的纹理（通过 glEGLImageTargetTexture2DOES）
    unsigned int m_inputTextureId;   // 对应 input  dma-buf（BGR888 路径使用）
    unsigned int m_outputTextureId;  // 对应 output dma-buf，绑定为 FBO 颜色附件

    // 离线处理路径的 CPU 上传纹理（processOfflinePackedToRgb888Dmabuf 使用）
    unsigned int m_offlineYTextureId;   // YUV 路径的 Y 平面 / RGB12 的高位字节
    unsigned int m_offlineUTextureId;   // YUV 路径的 U 平面
    unsigned int m_offlineVTextureId;   // YUV 路径的 V 平面
    unsigned int m_offlineRgbTextureId; // RGB 路径的合并 RGB/RGBA 纹理

    // ── [链路-7] 缓存的 draw call 状态 ──────────────────────────
    // 由 processOfflinePackedToRgb888Dmabuf() 设置，
    // renderFromCachedTextures() 直接复用，无需再次上传 CPU 数据
    int   m_cachedMode;      // shader 工作模式（0=BGR888 1=RGB8 2=YUV422 3=YUV420 4=YUV444 5=RGB10 6=RGB12）
    int   m_cachedSourceW;   // 源图宽度（像素）
    int   m_cachedSourceH;   // 源图高度（像素）
    int   m_cachedUvW;       // UV 平面宽度（YUV 降采样后）
    int   m_cachedUvH;       // UV 平面高度（YUV 降采样后）
    int   m_cachedHighBit;   // 是否为高位深（0=8bit, 1=10/12bit）
    float m_cachedMaxValue;  // 量化最大值（255 / 1023 / 4095）
};
