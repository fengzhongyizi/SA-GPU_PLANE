// ============================================================
// 完整处理链路概览
// ============================================================
// [链路-1] main.cpp          — 应用入口：创建管理器、注册QML类型、加载QML
// [链路-2] ScreenshotTestManager::start()
//                            — GPU初始化 + 扫描目录 + 触发首帧处理
// [链路-3] GpuShaderProcessor::initialize()
//                            — 分配EGL上下文、两块dma-buf、编译Shader、建FBO
// [链路-4] ScreenshotTestManager::buildFileList()
//                            — 扫描 /data/screenshots/raw_data，解析格式/分辨率，排序
// [链路-5] ScreenshotTestManager::loadAndProcess()
//                            — 从磁盘读取原始像素文件，调用GPU处理，发出 gpuFrameReady 信号
// [链路-6] GpuShaderProcessor::processOfflinePackedToRgb888Dmabuf()
//                            — CPU→GPU 纹理上传，执行格式转换Shader（YUV/RGB→RGB888）
// [链路-7] GpuShaderProcessor::renderFromCachedTextures()
//                            — 纯GPU重渲染（不重新上传，供Benchmark复用）
// [链路-8] VideoDmabufItem::onGpuFrameReady()
//                            — 接收gpuFrameReady信号，更新dmabuf参数，触发Qt Quick重绘
// [链路-9] VideoDmabufItem::updatePaintNode() / ensureDmabufTextureReady()
//                            — dma-buf fd → EGLImage → GL Texture → QSGSimpleTextureNode
// [链路-10] VideoDisplay.qml — QML界面，将QSGNode显示到屏幕
// （备用）DrmPlanePresenter  — 绕过Qt SceneGraph，直接用DRM Plane呈现dmabuf到显示器
// ============================================================

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QUrl>
#include <QDebug>

#include "src/managers/ScreenshotTestManager.h"
#include "src/managers/VideoDmabufItem.h"

// [链路-1] 应用入口
// 职责：
//   1. 创建 Qt 应用实例与事件循环
//   2. 创建 ScreenshotTestManager（持有 GpuShaderProcessor 和文件列表）
//   3. 将 C++ 类型暴露给 QML（类型注册 + 单例注册）
//   4. 加载 QML 根文件，等待 QML 就绪后再启动处理流程
int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);

    // 创建截图测试管理器，负责协调"文件加载 → GPU处理 → dmabuf输出"的完整流程
    // parent = &app，随应用生命周期自动销毁
    auto *screenshotMgr = new ScreenshotTestManager(&app);

    // 向 QML 注册 C++ 类型，模块名 "Managers.Video" 版本 1.0
    // VideoDmabufItem：可在 QML 中实例化的自定义 Quick Item，负责把 dma-buf 渲染到屏幕
    qmlRegisterType<VideoDmabufItem>("Managers.Video", 1, 0, "VideoDmabufItem");
    // ScreenshotManager：单例，QML 可直接访问 gpuFrameReady 信号和 nextFormat() 等接口
    qmlRegisterSingletonInstance("Managers.Video", 1, 0, "ScreenshotManager", screenshotMgr);

    QQmlApplicationEngine engine;
    const QUrl url(QStringLiteral("qrc:/qml/main.qml"));

    // 监听 QML 加载结果：
    //   - 加载失败（obj == nullptr）→ 退出程序
    //   - 加载成功 → 调用 start()，此时 VideoDmabufItem 已完成属性绑定，
    //     可安全地接收 gpuFrameReady 信号
    // 使用 Qt::QueuedConnection 确保回调在下一个事件循环迭代中执行，
    // 避免在 engine.load() 调用栈内同步触发后续操作
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreated,
                     &app, [url, screenshotMgr](QObject *obj, const QUrl &objUrl) {
                         if (!obj && url == objUrl) {
                             QCoreApplication::exit(-1);
                         } else if (obj && url == objUrl) {
                             qDebug() << "[main] QML loaded, starting screenshot test";
                             // → 进入 [链路-2] ScreenshotTestManager::start()
                             screenshotMgr->start();
                         }
                     }, Qt::QueuedConnection);

    engine.load(url);

    return app.exec();
}
