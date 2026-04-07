#include "ScreenshotTestManager.h"
#include "../hardware/GpuShaderProcessor.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTimer>
#include <algorithm>

// 截图原始数据目录（文件名中须包含格式和分辨率信息）
const char *ScreenshotTestManager::SCREENSHOT_DIR = "/data/screenshots/raw_data";

// ============================================================
// 匿名命名空间：文件名解析辅助函数
// ============================================================
namespace {

// ── 从文件路径解析格式字符串和分辨率 ────────────────────────
// 格式 token 示例：YUV420_8 / YUV422_10 / YUV444_12 / RGB_8 / RGB_10 / RGB_12
// 分辨率 token 示例：3840x2160 / 1920X1080
// 文件名大小写不敏感，'_' 和 '-' 均可分隔类型和位深
bool parseFormatAndSize(const QString &path, QString &format, int &width, int &height)
{
    const QString name = QFileInfo(path).fileName().toUpper();

    // 正则匹配格式 token（YUV420/422/444_8/10/12 或 RGB_8/10/12）
    QRegularExpression fmtRe("(YUV(?:420|422|444)_?(?:8|10|12)|RGB_?(?:8|10|12))");
    QRegularExpressionMatch fm = fmtRe.match(name);
    if (fm.hasMatch()) {
        QString tok = fm.captured(1);
        tok.remove('-');
        // 确保类型与位深之间有下划线分隔（兼容无分隔符的写法，如 "YUV42010"）
        if (!tok.contains('_')) {
            int pos = tok.lastIndexOf(QRegularExpression("(8|10|12)$"));
            if (pos > 0) tok.insert(pos, '_');
        }
        format = tok;
    }

    // 正则匹配分辨率（如 3840x2160 或 3840X2160）
    QRegularExpression szRe("(\\d{2,5})[Xx](\\d{2,5})");
    QRegularExpressionMatch sm = szRe.match(name);
    if (sm.hasMatch()) {
        width  = sm.captured(1).toInt();
        height = sm.captured(2).toInt();
    }

    return !format.isEmpty() && width > 0 && height > 0;
}

// ── 格式显示优先级（决定文件列表排序） ─────────────────────
// RGB 放在最前（位深由低到高），再按 YUV 子采样率分组（420→422→444），同组内位深升序
int formatPriority(const QString &fmt)
{
    if (fmt == "RGB_8")    return 0;
    if (fmt == "RGB_10")   return 1;
    if (fmt == "RGB_12")   return 2;
    if (fmt == "YUV420_8") return 3;
    if (fmt == "YUV420_10")return 4;
    if (fmt == "YUV420_12")return 5;
    if (fmt == "YUV422_8") return 6;
    if (fmt == "YUV422_10")return 7;
    if (fmt == "YUV422_12")return 8;
    if (fmt == "YUV444_8") return 9;
    if (fmt == "YUV444_10")return 10;
    if (fmt == "YUV444_12")return 11;
    return 99;
}

} // namespace

// ============================================================
// 构造 / 析构
// ============================================================
ScreenshotTestManager::ScreenshotTestManager(QObject *parent)
    : QObject(parent)
    , m_gpu(new GpuShaderProcessor())  // [链路-3] GPU 处理核心
    , m_currentIndex(-1)
    , m_currentFormatLabel("--")
    , m_sceneGraphActive(false)
    , m_benchWarmupFrames(30)    // 前 30 帧热身（等 GPU 进入稳定状态）
    , m_benchSampleFrames(300)   // 后 300 帧采样
    , m_benchTimer(nullptr)
    , m_benchFrameCount(0)
    , m_benchBytesAccum(0)
{
}

ScreenshotTestManager::~ScreenshotTestManager()
{
    stopBenchmark();
    delete m_gpu;
}

// ============================================================
// [链路-2] start()
// 调用方：main.cpp，QML 加载完成后通过 QueuedConnection 回调
// ============================================================
void ScreenshotTestManager::start()
{
    // 步骤1：初始化 GpuShaderProcessor（[链路-3]）
    // 分配 EGL/GLES2 上下文、两块 dma-buf、编译 shader、创建 FBO
    qDebug() << "[ScreenshotTestManager] Initializing GPU" << OUTPUT_WIDTH << "x" << OUTPUT_HEIGHT;
    if (!m_gpu->initialize(OUTPUT_WIDTH, OUTPUT_HEIGHT)) {
        qWarning() << "[ScreenshotTestManager] GpuShaderProcessor::initialize failed";
        return;
    }
    qDebug() << "[ScreenshotTestManager] GPU ready";

    // 步骤2：扫描目录，构建排序后的文件列表（[链路-4]）
    buildFileList();
    if (m_files.isEmpty()) {
        qWarning() << "[ScreenshotTestManager] No screenshot files found in" << SCREENSHOT_DIR;
        return;
    }

    // 步骤3：处理排序第一个文件（通常为 RGB_8）→ [链路-5]
    loadAndProcess(0);
}

// 切换到下一个格式并处理（QML 按钮触发）
void ScreenshotTestManager::nextFormat()
{
    if (m_files.isEmpty()) return;
    const int next = (m_currentIndex + 1) % m_files.size();
    loadAndProcess(next);
}

// 返回 output dma-buf fd（VideoDmabufItem 用此 fd 创建 EGLImage → [链路-9]）
int ScreenshotTestManager::gpuOutputDmabufFd() const
{
    if (!m_gpu || !m_gpu->isReady()) return -1;
    return m_gpu->destinationBufferFd();
}

// 返回 output 行字节数（VideoDmabufItem 传给 EGL_DMA_BUF_PLANE0_PITCH_EXT）
int ScreenshotTestManager::gpuOutputStrideBytes() const
{
    if (!m_gpu || !m_gpu->isReady()) return 0;
    return m_gpu->destinationStrideBytes();
}

void ScreenshotTestManager::setSceneGraphDmabufActive(bool active)
{
    m_sceneGraphActive = active;
    qDebug() << "[ScreenshotTestManager] sceneGraphActive=" << active;
}

// ============================================================
// [链路-4] buildFileList()
// ============================================================
// 扫描 SCREENSHOT_DIR，满足条件的文件加入 m_files 列表并按格式排序：
//   · 仅接受 .yuv 和 .bin 扩展名
//   · 文件名须能解析出合法的格式 token 和分辨率 token
//   · 排序规则：RGB 优先，同组内位深由低到高，YUV 按子采样率分组
void ScreenshotTestManager::buildFileList()
{
    m_files.clear();

    QDir dir(SCREENSHOT_DIR);
    if (!dir.exists()) {
        qWarning() << "[ScreenshotTestManager] Directory not found:" << SCREENSHOT_DIR;
        return;
    }

    const QStringList entries = dir.entryList(QDir::Files);
    for (const QString &name : entries) {
        // 只接受 .yuv（YUV 裸数据）和 .bin（二进制打包）文件
        if (!name.endsWith(".yuv", Qt::CaseInsensitive) &&
            !name.endsWith(".bin", Qt::CaseInsensitive))
            continue;

        const QString path = dir.absoluteFilePath(name);
        QString fmt;
        int w = 0, h = 0;
        // 从文件名解析格式字符串和分辨率（失败则跳过此文件）
        if (!parseFormatAndSize(path, fmt, w, h)) {
            qDebug() << "[ScreenshotTestManager] skip (cannot parse):" << name;
            continue;
        }
        m_files.append({path, fmt, w, h});
        qDebug() << "[ScreenshotTestManager] found:" << fmt << w << "x" << h << name;
    }

    // 按 formatPriority() 升序排列（RGB_8 排最前，便于首次显示最简单的格式）
    std::sort(m_files.begin(), m_files.end(), [](const FileEntry &a, const FileEntry &b) {
        return formatPriority(a.format) < formatPriority(b.format);
    });

    qDebug() << "[ScreenshotTestManager]" << m_files.size() << "files found, order:";
    for (int i = 0; i < m_files.size(); ++i) {
        qDebug() << " " << i << ":" << m_files[i].format;
    }
}

// ============================================================
// [链路-5] loadAndProcess()
// ============================================================
// 流程：
//   1. 从磁盘读取原始像素数据（QFile::readAll → QByteArray）
//   2. 调用 GpuShaderProcessor::processOfflinePackedToRgb888Dmabuf() → [链路-6]
//      CPU 上传纹理 → Shader 格式转换 → 结果写入 output dma-buf
//   3. 更新 m_currentFormatLabel 属性（触发 QML 绑定刷新）
//   4. emit gpuFrameReady() → [链路-8] 通知 VideoDmabufItem 重绘
//   5. startBenchmark() 启动连续渲染计时
bool ScreenshotTestManager::loadAndProcess(int index)
{
    if (index < 0 || index >= m_files.size()) return false;

    const FileEntry &e = m_files[index];
    qDebug() << "[ScreenshotTestManager] Loading" << e.format << "from" << e.path;

    // 步骤1：读取原始像素文件（一次性全部读入内存）
    QFile file(e.path);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "[ScreenshotTestManager] Cannot open:" << e.path;
        return false;
    }
    const QByteArray data = file.readAll();
    file.close();

    if (data.isEmpty()) {
        qWarning() << "[ScreenshotTestManager] File is empty:" << e.path;
        return false;
    }

    // 步骤2：GPU 格式转换（CPU→GPU 纹理上传 + Shader 执行）→ [链路-6]
    if (!m_gpu->processOfflinePackedToRgb888Dmabuf(data, e.format, e.width, e.height)) {
        qWarning() << "[ScreenshotTestManager] GPU processing failed for" << e.format;
        return false;
    }

    // 步骤3：缓存原始数据供 Benchmark 复用（benchmark 不再读文件，仅重复 GPU 渲染）
    m_benchData    = data;
    m_currentIndex = index;

    // 步骤4：更新格式标签属性（通知 QML 界面显示当前格式名）
    const QString label = e.format + "_" + QString::number(e.width) + "x" + QString::number(e.height);
    if (m_currentFormatLabel != label) {
        m_currentFormatLabel = label;
        emit currentFormatLabelChanged(label);
    }

    qDebug() << "[ScreenshotTestManager] GPU frame ready:" << label;

    // 步骤5：通知 VideoDmabufItem GPU 帧已就绪 → [链路-8]
    emit gpuFrameReady();

    // 步骤6：启动 Benchmark（interval=0 定时器，在事件循环空闲时不断渲染）
    startBenchmark();
    return true;
}

// ============================================================
// Benchmark：测量纯 GPU shader 吞吐量
// ============================================================
// 策略：先热身 m_benchWarmupFrames 帧（排除 GPU pipeline 启动延迟），
//       再采样 m_benchSampleFrames 帧，全部完成后打印 fps 和 MB/s。
void ScreenshotTestManager::startBenchmark()
{
    stopBenchmark();

    if (m_currentIndex < 0 || m_currentIndex >= m_files.size()) return;
    const FileEntry &e = m_files[m_currentIndex];

    m_benchFrameCount = 0;
    m_benchBytesAccum = 0;
    m_benchElapsed.invalidate();

    qDebug().nospace()
        << "[ScreenshotTestManager][Benchmark] start"
        << " format=" << e.format
        << " src=" << e.width << "x" << e.height
        << " warmup=" << m_benchWarmupFrames
        << " samples=" << m_benchSampleFrames;

    // interval=0：每次事件循环空闲时立即触发，最大化 GPU 利用率
    m_benchTimer = new QTimer(this);
    m_benchTimer->setInterval(0);
    connect(m_benchTimer, &QTimer::timeout,
            this, &ScreenshotTestManager::onBenchmarkTick);
    m_benchTimer->start();
}

void ScreenshotTestManager::stopBenchmark()
{
    if (m_benchTimer) {
        m_benchTimer->stop();
        m_benchTimer->deleteLater();
        m_benchTimer = nullptr;
    }
    m_benchFrameCount = 0;
    m_benchBytesAccum = 0;
    m_benchElapsed.invalidate();
}

// ============================================================
// [链路-7] onBenchmarkTick()
// 调用方：QTimer（interval=0）
// ============================================================
// 每次回调执行一次纯 GPU 渲染（不重新上传 CPU 数据）：
//   - 前 m_benchWarmupFrames 帧：热身，不计时
//   - 第 m_benchWarmupFrames 帧结束时：启动计时器
//   - 之后 m_benchSampleFrames 帧：累积字节数
//   - 采样完成：计算并打印 fps / MB/s / MiB/s / 平均帧时
void ScreenshotTestManager::onBenchmarkTick()
{
    if (m_currentIndex < 0 || m_currentIndex >= m_files.size()) {
        stopBenchmark();
        return;
    }
    const FileEntry &e = m_files[m_currentIndex];

    // [链路-7] 纯 GPU 重渲染（复用已上传纹理，测量 shader 吞吐）
    if (!m_gpu->renderFromCachedTextures()) {
        qWarning() << "[ScreenshotTestManager][Benchmark] GPU tick failed, stopping";
        stopBenchmark();
        return;
    }

    ++m_benchFrameCount;

    // 热身阶段结束：重置计数器并启动精确计时
    if (m_benchFrameCount == m_benchWarmupFrames) {
        m_benchBytesAccum = 0;
        m_benchElapsed.restart();
        qDebug() << "[ScreenshotTestManager][Benchmark] warmup done, measuring...";
        return;
    }

    if (m_benchFrameCount <= m_benchWarmupFrames) return;  // 仍在热身中

    const int measured = m_benchFrameCount - m_benchWarmupFrames;
    // 每帧处理的原始像素量 = width * height * 3（RGB888）
    m_benchBytesAccum += static_cast<qint64>(e.width) * e.height * 3;

    if (measured < m_benchSampleFrames) return;  // 采样未满，继续

    // ── 采样完成，计算统计指标 ─────────────────────────────────
    const qint64 elapsedMs = m_benchElapsed.elapsed();
    if (elapsedMs <= 0) { stopBenchmark(); return; }

    const double fps   = static_cast<double>(measured) * 1000.0 / elapsedMs;
    const double mbps  = static_cast<double>(m_benchBytesAccum) * 1000.0 / elapsedMs / 1e6;
    const double mibps = static_cast<double>(m_benchBytesAccum) * 1000.0 / elapsedMs / (1024.0*1024.0);
    const double avgMs = static_cast<double>(elapsedMs) / measured;

    qDebug().nospace()
        << "[ScreenshotTestManager][Benchmark] result"
        << " format="       << e.format
        << " src="          << e.width << "x" << e.height
        << " samples="      << measured
        << " elapsed_ms="   << elapsedMs
        << " avg_ms/frame=" << QString::number(avgMs, 'f', 2)
        << " fps="          << QString::number(fps, 'f', 1)
        << " throughput="   << QString::number(mbps, 'f', 1) << "MB/s"
        << " ("             << QString::number(mibps, 'f', 1) << "MiB/s)";

    stopBenchmark();
}
