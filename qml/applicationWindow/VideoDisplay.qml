// ============================================================
// [链路-10] VideoDisplay.qml
// ============================================================
// 职责：最终显示组件，将 GPU 输出的 RGB888 dma-buf 帧呈现给用户。
//
// 显示链路回顾：
//   [链路-6] GpuShaderProcessor：YUV/RGB 原始数据 → RGB888 → output dma-buf
//   [链路-8] ScreenshotTestManager::gpuFrameReady 信号
//         → VideoDmabufItem::onGpuFrameReady()：更新 dma-buf 参数
//   [链路-9] VideoDmabufItem::updatePaintNode()：
//         dma-buf fd → EGLImage → GL Texture → QSGSimpleTextureNode
//   [链路-10] 本文件：Qt Quick 渲染器将 QSGSimpleTextureNode 合成到屏幕
//
// 组件结构：
//   Rectangle（黑色背景）
//   └── VideoDmabufItem（z=0）：主显示区域，全屏填充
//   └── Text "Loading..."（z=1）：首帧就绪前的占位提示
//         条件：observedFrameSerial === 0（尚未收到任何 gpuFrameReady 信号）
// ============================================================
import QtQuick 2.12
import QtQuick.Controls 2.5
import Managers.Video 1.0  // 注册模块，包含 VideoDmabufItem 和 ScreenshotManager 单例

Rectangle {
    id: root
    color: "#000000"  // 黑色背景，在 GPU 帧未就绪时不显示白色闪烁

    // ── [链路-9 → 链路-10] 核心显示组件 ─────────────────────────
    // VideoDmabufItem 通过 EGLImage 将 GpuShaderProcessor 的 output dma-buf
    // 零拷贝渲染到 Qt Quick SceneGraph，无需 CPU 读回
    VideoDmabufItem {
        id: videoDmabufItem
        anchors.fill: parent          // 全屏显示 GPU 输出帧
        videoManager: ScreenshotManager  // 绑定到 C++ 单例：监听 gpuFrameReady 信号
        z: 0
    }

    // ── 加载占位符 ─────────────────────────────────────────────
    // observedFrameSerial 由 VideoDmabufItem 维护：
    //   · 首次为 0（GPU 尚未完成初始化或首帧处理）
    //   · 每收到一次 gpuFrameReady 信号后递增 1
    // 当序号非零时隐藏，说明至少有一帧 GPU 数据已渲染到屏幕
    Text {
        anchors.centerIn: parent
        text           : "Loading..."
        color          : "#888888"
        font.pixelSize : 60
        font.bold      : true
        visible        : videoDmabufItem.observedFrameSerial === 0
        z              : 1  // 显示在 VideoDmabufItem 之上，确保在黑屏时可见
    }
}
