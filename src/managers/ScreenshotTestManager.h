#pragma once

// ============================================================
// [链路-2 / 链路-4 / 链路-5]  ScreenshotTestManager
// ============================================================
// 职责：协调"文件扫描 → 文件加载 → GPU处理 → 帧就绪通知 → Benchmark"的完整流程。
//
// 关键流程：
//   start()          → [链路-2] GPU初始化 + buildFileList() + loadAndProcess(0)
//   buildFileList()  → [链路-4] 扫描目录，解析文件名格式/分辨率，按格式排序
//   loadAndProcess() → [链路-5] 读文件字节 → 调GPU处理 → emit gpuFrameReady → startBenchmark
//   onBenchmarkTick()→ [链路-7] 连续调用 renderFromCachedTextures()，统计fps/吞吐
//
// 与 VideoDmabufItem 的协作：
//   - ScreenshotTestManager 向 QML 暴露为单例（ScreenshotManager）
//   - VideoDmabufItem 通过"videoManager"属性持有 ScreenshotTestManager 指针
//   - gpuFrameReady 信号触发 VideoDmabufItem 刷新 EGLImage 和 QSG 节点
//   - gpuOutputDmabufFd() / gpuOutputStrideBytes() 供 VideoDmabufItem 零拷贝取帧
// ============================================================

#include <QObject>
#include <QList>
#include <QByteArray>
#include <QElapsedTimer>
#include <QString>

class GpuShaderProcessor;
class QTimer;

class ScreenshotTestManager : public QObject
{
    Q_OBJECT
    // QML 属性：当前正在显示的格式标签，如 "YUV420_10_3840x2160"
    Q_PROPERTY(QString currentFormatLabel READ currentFormatLabel NOTIFY currentFormatLabelChanged)

public:
    explicit ScreenshotTestManager(QObject *parent = nullptr);
    ~ScreenshotTestManager();

    // [链路-2] 启动入口：初始化 GPU，扫描文件列表，处理第一帧（RGB_8 优先）
    void start();

    // ── GPU 输出接口（供 VideoDmabufItem 零拷贝取帧）──────────
    // [链路-5→9] 返回 output dma-buf 的文件描述符（VideoDmabufItem 用此创建 EGLImage）
    Q_INVOKABLE int  gpuOutputDmabufFd()     const;
    Q_INVOKABLE int  gpuOutputWidth()        const { return OUTPUT_WIDTH; }
    Q_INVOKABLE int  gpuOutputHeight()       const { return OUTPUT_HEIGHT; }
    Q_INVOKABLE int  gpuOutputStrideBytes()  const;
    // QML 调用，通知 ScreenshotTestManager Qt Quick SceneGraph 已就绪
    Q_INVOKABLE void setSceneGraphDmabufActive(bool active);

    QString currentFormatLabel() const { return m_currentFormatLabel; }

public slots:
    // QML 调用：切换到下一个格式文件（循环）
    void nextFormat();

signals:
    // [链路-5→8] GPU 处理完成，VideoDmabufItem 收到此信号后请求重绘
    void gpuFrameReady();
    void currentFormatLabelChanged(const QString &label);

private slots:
    // [链路-7] Benchmark 定时器回调：每帧调用 renderFromCachedTextures()，
    // 累积帧数，达到采样数后计算 fps/吞吐并打印结果
    void onBenchmarkTick();

private:
    // 文件列表条目：从文件名解析出的格式、分辨率信息
    struct FileEntry {
        QString path;
        QString format;  // 格式标准化字符串，如 "RGB_8" / "YUV420_10"
        int     width;
        int     height;
    };

    // [链路-4] 扫描 SCREENSHOT_DIR，过滤 .yuv/.bin 文件，解析文件名，按格式排序
    void buildFileList();

    // [链路-5] 从磁盘读取第 index 个文件，调用 GPU 处理，发出 gpuFrameReady
    bool loadAndProcess(int index);

    // 启动/停止 Benchmark 定时器（interval=0，在事件循环空闲时不断触发）
    void startBenchmark();
    void stopBenchmark();

    GpuShaderProcessor *m_gpu;          // GPU 处理核心（[链路-3/6/7]）
    QList<FileEntry>    m_files;        // 已排序的可用文件列表
    int                 m_currentIndex; // 当前显示的文件索引
    QString             m_currentFormatLabel; // 格式标签（暴露给 QML）
    bool                m_sceneGraphActive;   // Qt Quick SceneGraph 是否就绪

    // ── Benchmark 状态 ────────────────────────────────────────
    int           m_benchWarmupFrames;  // 热身帧数（前 N 帧丢弃，排除 JIT 影响）
    int           m_benchSampleFrames;  // 采样帧数（后 M 帧计时）
    QTimer       *m_benchTimer;         // interval=0 的计时器，每帧触发一次 drawcall
    int           m_benchFrameCount;    // 已执行帧数（含热身）
    QElapsedTimer m_benchElapsed;       // 热身结束后开始计时
    qint64        m_benchBytesAccum;    // 累积处理的原始像素字节数（计算吞吐量用）
    QByteArray    m_benchData;          // 当前文件原始数据（benchmark 期间保持引用）

    // 输出分辨率常量（固定 4K 输出，与 GPU dma-buf 大小对应）
    static const int    OUTPUT_WIDTH  = 3840;
    static const int    OUTPUT_HEIGHT = 2160;
    static const char  *SCREENSHOT_DIR;  // 截图目录（"/data/screenshots/raw_data"）
};
