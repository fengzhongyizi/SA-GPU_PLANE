#include "DrmPlanePresenter.h"

#include <QDebug>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

// ============================================================
// 构造 / 析构
// ============================================================
DrmPlanePresenter::DrmPlanePresenter()
    : m_drmFd(-1)
    , m_connectorId(0)
    , m_crtcId(0)
    , m_planeId(0)
    , m_displayWidth(0)
    , m_displayHeight(0)
    , m_ready(false)
{
}

DrmPlanePresenter::~DrmPlanePresenter()
{
    releaseHandles();
}

// ============================================================
// initialize()
// ============================================================
// 初始化 DRM 显示管线：
//   1. openDrmCard()：依次尝试 /dev/dri/card0~3，打开第一个成功的
//   2. drmSetClientCap(UNIVERSAL_PLANES)：枚举所有类型的 plane（包括 Overlay）
//   3. selectDisplayPipe()：找已连接且有模式的 connector → encoder → CRTC
//   4. selectPlaneForRgb888()：在该 CRTC 下选支持 RGB888 的最优 plane
//   5. promotePlaneZpos()：将 plane z-order 提到最高（可选，失败不阻断）
bool DrmPlanePresenter::initialize(int displayWidth, int displayHeight)
{
    releaseHandles();

    m_displayWidth  = displayWidth;
    m_displayHeight = displayHeight;
    m_rejectedPlaneIds.clear();

    // 步骤1：打开 DRM 卡
    m_drmFd = openDrmCard();
    if (m_drmFd < 0) {
        qWarning() << "[DrmPlanePresenter] cannot open DRM card";
        return false;
    }

    // 步骤2：启用 UNIVERSAL_PLANES 能力，使枚举 API 返回所有类型的 plane
    // 默认情况下 DRM 只枚举 Primary plane，此 cap 开启后可见 Overlay/Cursor
    if (drmSetClientCap(m_drmFd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0) {
        qWarning() << "[DrmPlanePresenter] DRM_CLIENT_CAP_UNIVERSAL_PLANES failed";
        releaseHandles();
        return false;
    }

    // 步骤3：遍历 connector，确定活跃的 connector + CRTC
    if (!selectDisplayPipe()) {
        qWarning() << "[DrmPlanePresenter] failed to select display pipe";
        releaseHandles();
        return false;
    }

    // 步骤4：在该 CRTC 下找支持 RGB888 的 plane
    if (!selectPlaneForRgb888()) {
        qWarning() << "[DrmPlanePresenter] no RGB888 plane found";
        releaseHandles();
        return false;
    }

    // 步骤5：提升 plane z-order（失败不致命，图像可能被遮挡但不崩溃）
    if (!promotePlaneZpos()) {
        qWarning() << "[DrmPlanePresenter] cannot promote plane zpos, image may be hidden behind primary plane";
    }

    m_ready = true;
    qDebug() << "[DrmPlanePresenter] ready card fd=" << m_drmFd
             << "connector=" << m_connectorId
             << "crtc=" << m_crtcId
             << "plane=" << m_planeId;
    return true;
}

// ============================================================
// presentRgb888Dmabuf()
// ============================================================
// 将 dma-buf 数据帧提交到硬件 Plane 并输出到显示器：
//   1. 查找或导入 dma-buf → DRM FB（ImportedFb 缓存）
//   2. drmModeSetPlane()：硬件扫描输出 FB 到 Plane
//      参数：dest rectangle（显示区域）使用全屏，src rectangle 使用 FB 完整尺寸（<< 16 为 16.16 定点数）
//   3. 若 EINVAL，将当前 plane 加入拒绝列表，重新选 plane 后重试
bool DrmPlanePresenter::presentRgb888Dmabuf(int dmabufFd,
                                            int width,
                                            int height,
                                            int strideBytes,
                                            int shiftUpPixels)
{
    if (!m_ready || dmabufFd < 0 || width <= 0 || height <= 0 || strideBytes <= 0) {
        return false;
    }

    // 优先从缓存取已注册的 FB（避免重复导入同一 dma-buf）
    ImportedFb *imported = findImportedFb(dmabufFd, width, height, strideBytes);
    if (!imported) {
        // 缓存未命中：导入 dma-buf 为 DRM FB
        imported = importDmabufAsFb(dmabufFd, width, height, strideBytes);
    }

    if (!imported) {
        return false;
    }

    // 水平偏移量限制：不超过 displayWidth-1
    const int maxShift = std::max(0, m_displayWidth - 1);
    const int clampedShift = std::max(0, std::min(shiftUpPixels, maxShift));

    // drmModeSetPlane 参数说明：
    //   crtc_x/y：目标矩形左上角（在 CRTC 坐标系中）→ 偏移后的位置
    //   crtc_w/h：目标矩形尺寸 → 整个显示区域
    //   src_x/y/w/h：源矩形（16.16 定点数，即整数 << 16）→ FB 的完整内容
    auto setPlane = [&]() {
        return drmModeSetPlane(m_drmFd,
                               m_planeId,
                               m_crtcId,
                               imported->fbId,
                               0,                   // flags
                               clampedShift, 0,     // dest x, y
                               static_cast<uint32_t>(m_displayWidth),
                               static_cast<uint32_t>(m_displayHeight),
                               0, 0,                // src x, y（16.16 定点）
                               static_cast<uint32_t>(width)  << 16,
                               static_cast<uint32_t>(height) << 16);
    };

    int ret = setPlane();
    if (ret != 0) {
        const int firstErrno = errno;
        qWarning() << "[DrmPlanePresenter] drmModeSetPlane failed, errno=" << firstErrno
                   << "plane=" << m_planeId;

        if (firstErrno == EINVAL) {
            // plane 不支持此格式/尺寸组合：加入拒绝列表，重新选择其他 plane 重试
            m_rejectedPlaneIds.push_back(m_planeId);
            if (selectPlaneForRgb888()) {
                promotePlaneZpos();
                qWarning() << "[DrmPlanePresenter] retry with plane" << m_planeId;
                ret = setPlane();
                if (ret == 0) {
                    return true;
                }
                qWarning() << "[DrmPlanePresenter] retry drmModeSetPlane failed, errno=" << errno
                           << "plane=" << m_planeId;
            } else {
                qWarning() << "[DrmPlanePresenter] no more usable planes for RGB888 linear";
            }
        }

        return false;
    }

    return true;
}

// 关闭 Plane：提交 fbId=0，通知硬件停止扫描该平面
void DrmPlanePresenter::disablePlane()
{
    if (!m_ready) {
        return;
    }

    drmModeSetPlane(m_drmFd, m_planeId, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

// ── 打开 DRM 卡 ─────────────────────────────────────────────
// 遍历 /dev/dri/card0 ~ card3，返回第一个成功打开的 fd
int DrmPlanePresenter::openDrmCard()
{
    for (int card = 0; card < 4; ++card) {
        char path[32] = {};
        std::snprintf(path, sizeof(path), "/dev/dri/card%d", card);
        const int fd = ::open(path, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            qDebug() << "[DrmPlanePresenter] using" << path;
            return fd;
        }
    }

    return -1;
}

// ── 选择显示管线（connector → encoder → CRTC）──────────────
// 条件：connector 状态为 connected 且有可用显示模式
// 策略：优先使用 connector 当前绑定的 encoder/CRTC，其次扫描所有可用 encoder
bool DrmPlanePresenter::selectDisplayPipe()
{
    drmModeRes *resources = drmModeGetResources(m_drmFd);
    if (!resources) {
        return false;
    }

    // 保存所有 CRTC ID，供 findCrtcIndex() 计算 plane 位掩码
    m_crtcIds.assign(resources->crtcs, resources->crtcs + resources->count_crtcs);

    bool found = false;
    for (int i = 0; i < resources->count_connectors && !found; ++i) {
        drmModeConnector *connector = drmModeGetConnector(m_drmFd, resources->connectors[i]);
        if (!connector) {
            continue;
        }

        const bool connected = connector->connection == DRM_MODE_CONNECTED;
        const bool hasModes  = connector->count_modes > 0;
        if (!connected || !hasModes) {
            drmModeFreeConnector(connector);
            continue;
        }

        // 尝试获取活跃的 encoder（先查当前绑定的，再遍历所有可用 encoder）
        drmModeEncoder *encoder = nullptr;
        if (connector->encoder_id != 0) {
            encoder = drmModeGetEncoder(m_drmFd, connector->encoder_id);
        }

        if (!encoder) {
            for (int j = 0; j < connector->count_encoders; ++j) {
                encoder = drmModeGetEncoder(m_drmFd, connector->encoders[j]);
                if (encoder) {
                    break;
                }
            }
        }

        if (!encoder) {
            drmModeFreeConnector(connector);
            continue;
        }

        m_connectorId = connector->connector_id;
        m_crtcId      = encoder->crtc_id;  // encoder 当前绑定的 CRTC
        found = (m_connectorId != 0 && m_crtcId != 0);

        drmModeFreeEncoder(encoder);
        drmModeFreeConnector(connector);
    }

    drmModeFreeResources(resources);
    return found;
}

// ── 选择支持 RGB888 的 DRM Plane ────────────────────────────
// 策略：
//   1. 过滤：plane 须支持当前 CRTC（possible_crtcs 位掩码），且支持 DRM_FORMAT_RGB888
//   2. 过滤：跳过已在 m_rejectedPlaneIds 中的 plane
//   3. 评分：Overlay(3) > Primary(2) > Cursor(1)
//   4. 同分时选 z-order（zpos）较高的 plane
bool DrmPlanePresenter::selectPlaneForRgb888()
{
    drmModePlaneRes *planeRes = drmModeGetPlaneResources(m_drmFd);
    if (!planeRes) {
        return false;
    }

    const int crtcIndex = findCrtcIndex(m_crtcId);
    if (crtcIndex < 0) {
        drmModeFreePlaneResources(planeRes);
        return false;
    }

    bool     found     = false;
    int      bestScore = -1;
    uint64_t bestZpos  = 0;

    m_planeId = 0;

    for (uint32_t i = 0; i < planeRes->count_planes; ++i) {
        drmModePlane *plane = drmModeGetPlane(m_drmFd, planeRes->planes[i]);
        if (!plane) {
            continue;
        }

        // 跳过已知不可用的 plane
        if (std::find(m_rejectedPlaneIds.begin(), m_rejectedPlaneIds.end(), plane->plane_id) != m_rejectedPlaneIds.end()) {
            drmModeFreePlane(plane);
            continue;
        }

        // 检查该 plane 是否支持当前 CRTC（possible_crtcs 是按 crtcIndex 的位掩码）
        const bool supportsCrtc = (plane->possible_crtcs & (1u << crtcIndex)) != 0;
        if (!supportsCrtc) {
            drmModeFreePlane(plane);
            continue;
        }

        // 检查是否支持 DRM_FORMAT_RGB888
        bool supportsRgb888 = false;
        for (uint32_t f = 0; f < plane->count_formats; ++f) {
            if (plane->formats[f] == DRM_FORMAT_RGB888) {
                supportsRgb888 = true;
                break;
            }
        }

        if (supportsRgb888) {
            const uint64_t planeType = queryPlaneType(plane->plane_id);
            const uint64_t planeZpos = queryPlaneZpos(plane->plane_id);

            // 评分：Overlay > Primary > Cursor
            int score = 0;
            if (planeType == DRM_PLANE_TYPE_OVERLAY) {
                score = 3;
            } else if (planeType == DRM_PLANE_TYPE_PRIMARY) {
                score = 2;
            } else if (planeType == DRM_PLANE_TYPE_CURSOR) {
                score = 1;
            }

            // 选得分最高的，同分选 z-order 最大的
            if (!found || score > bestScore || (score == bestScore && planeZpos > bestZpos)) {
                m_planeId  = plane->plane_id;
                bestScore  = score;
                bestZpos   = planeZpos;
                found      = true;
            }
        }

        drmModeFreePlane(plane);
    }

    if (found) {
        const uint64_t selectedType = queryPlaneType(m_planeId);
        const uint64_t selectedZpos = queryPlaneZpos(m_planeId);
        qDebug() << "[DrmPlanePresenter] selected plane" << m_planeId
                 << "type=" << selectedType
                 << "zpos=" << selectedZpos;
    }

    drmModeFreePlaneResources(planeRes);
    return found;
}

// ── 提升 Plane z-order（zpos 属性）到允许的最大值 ──────────
// 目的：确保 Overlay Plane 渲染在 Primary Plane 之上（不被遮挡）
// 通过 DRM atomic property API 设置（需要 plane 的 zpos 属性可写）
bool DrmPlanePresenter::promotePlaneZpos()
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(m_drmFd, m_planeId, DRM_MODE_OBJECT_PLANE);
    if (!props) {
        return false;
    }

    bool done = false;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes *prop = drmModeGetProperty(m_drmFd, props->props[i]);
        if (!prop) {
            continue;
        }

        const bool isZpos      = std::strcmp(prop->name, "zpos") == 0;
        const bool mutableProp = (prop->flags & DRM_MODE_PROP_IMMUTABLE) == 0;
        if (!isZpos || !mutableProp) {
            drmModeFreeProperty(prop);
            continue;
        }

        // 如果是 range 类型，取允许的最大值；否则保持当前值
        uint64_t targetZpos = props->prop_values[i];
        if ((prop->flags & DRM_MODE_PROP_RANGE) && prop->count_values >= 2) {
            targetZpos = prop->values[1];  // values[0]=min, values[1]=max
        }

        // 使用 drmModeObjectSetProperty 设置（原子接口）
        const int ret = drmModeObjectSetProperty(m_drmFd,
                                                 m_planeId,
                                                 DRM_MODE_OBJECT_PLANE,
                                                 prop->prop_id,
                                                 targetZpos);
        done = (ret == 0);
        if (done) {
            qDebug() << "[DrmPlanePresenter] plane" << m_planeId << "zpos set to" << targetZpos;
        } else {
            qWarning() << "[DrmPlanePresenter] failed to set zpos, errno=" << errno;
        }

        drmModeFreeProperty(prop);
        break;
    }

    drmModeFreeObjectProperties(props);
    return done;
}

// ── 查询 plane type（Primary/Overlay/Cursor） ────────────────
// 通过 DRM object properties 接口读取 "type" 属性值
uint64_t DrmPlanePresenter::queryPlaneType(uint32_t planeId) const
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(m_drmFd, planeId, DRM_MODE_OBJECT_PLANE);
    if (!props) {
        return 0;
    }

    uint64_t value = 0;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes *prop = drmModeGetProperty(m_drmFd, props->props[i]);
        if (!prop) {
            continue;
        }

        if (std::strcmp(prop->name, "type") == 0) {
            value = props->prop_values[i];
            drmModeFreeProperty(prop);
            break;
        }

        drmModeFreeProperty(prop);
    }

    drmModeFreeObjectProperties(props);
    return value;
}

// ── 查询 plane zpos（z-order） ───────────────────────────────
uint64_t DrmPlanePresenter::queryPlaneZpos(uint32_t planeId) const
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(m_drmFd, planeId, DRM_MODE_OBJECT_PLANE);
    if (!props) {
        return 0;
    }

    uint64_t value = 0;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes *prop = drmModeGetProperty(m_drmFd, props->props[i]);
        if (!prop) {
            continue;
        }

        if (std::strcmp(prop->name, "zpos") == 0) {
            value = props->prop_values[i];
            drmModeFreeProperty(prop);
            break;
        }

        drmModeFreeProperty(prop);
    }

    drmModeFreeObjectProperties(props);
    return value;
}

// ── 在 m_crtcIds 中查找 CRTC 的位掩码索引 ───────────────────
// DRM plane 的 possible_crtcs 字段是按索引（而非 ID）的位掩码
int DrmPlanePresenter::findCrtcIndex(uint32_t crtcId) const
{
    for (std::size_t i = 0; i < m_crtcIds.size(); ++i) {
        if (m_crtcIds[i] == crtcId) {
            return static_cast<int>(i);
        }
    }

    return -1;
}

// ── 在 FB 缓存中查找已注册的条目 ────────────────────────────
// 匹配条件：dma-buf fd + 宽 + 高 + stride 完全一致
DrmPlanePresenter::ImportedFb *DrmPlanePresenter::findImportedFb(int dmabufFd, int width, int height, int strideBytes)
{
    for (auto &fb : m_importedFbs) {
        if (fb.dmabufFd == dmabufFd &&
            fb.width    == width    &&
            fb.height   == height   &&
            fb.strideBytes == strideBytes) {
            return &fb;
        }
    }

    return nullptr;
}

// ── 将 dma-buf fd 导入为 DRM FB ─────────────────────────────
// 步骤：
//   1. drmPrimeFDToHandle()：在 DRM 内核中将 dma-buf fd 转为 GEM handle
//   2. drmModeAddFB2()：以 GEM handle + 格式（DRM_FORMAT_RGB888）+ stride 注册 FB
// 注册成功后将条目添加到 m_importedFbs 缓存
DrmPlanePresenter::ImportedFb *DrmPlanePresenter::importDmabufAsFb(int dmabufFd, int width, int height, int strideBytes)
{
    uint32_t handles[4] = {};
    uint32_t pitches[4] = {};
    uint32_t offsets[4] = {};

    uint32_t gemHandle = 0;
    // 将 dma-buf fd 转为当前 DRM 文件描述符上下文中的 GEM handle
    if (drmPrimeFDToHandle(m_drmFd, dmabufFd, &gemHandle) != 0 || gemHandle == 0) {
        qWarning() << "[DrmPlanePresenter] drmPrimeFDToHandle failed, errno=" << errno
                   << "fd=" << dmabufFd;
        return nullptr;
    }

    handles[0] = gemHandle;
    pitches[0] = static_cast<uint32_t>(strideBytes);  // 行字节数（stride）
    offsets[0] = 0;

    uint32_t fbId = 0;
    // 注册 DRM Framebuffer：告知内核此缓冲区是 RGB888 格式的帧缓冲
    const int ret = drmModeAddFB2(m_drmFd,
                                  static_cast<uint32_t>(width),
                                  static_cast<uint32_t>(height),
                                  DRM_FORMAT_RGB888,
                                  handles,
                                  pitches,
                                  offsets,
                                  &fbId,
                                  0);
    if (ret != 0 || fbId == 0) {
        qWarning() << "[DrmPlanePresenter] drmModeAddFB2 failed, errno=" << errno
                   << "fd=" << dmabufFd;

        // 注册失败时关闭 GEM handle，防止内核资源泄漏
        drm_gem_close gemClose = {};
        gemClose.handle = gemHandle;
        drmIoctl(m_drmFd, DRM_IOCTL_GEM_CLOSE, &gemClose);
        return nullptr;
    }

    m_importedFbs.push_back({dmabufFd, gemHandle, fbId, width, height, strideBytes});
    return &m_importedFbs.back();
}

// ── 释放所有已注册的 DRM FB ─────────────────────────────────
void DrmPlanePresenter::releaseImportedFbs()
{
    for (const auto &fb : m_importedFbs) {
        // 先注销 FB（drmModeRmFB），再关闭 GEM handle
        if (fb.fbId != 0 && m_drmFd >= 0) {
            drmModeRmFB(m_drmFd, fb.fbId);
        }

        if (fb.gemHandle != 0 && m_drmFd >= 0) {
            drm_gem_close gemClose = {};
            gemClose.handle = fb.gemHandle;
            drmIoctl(m_drmFd, DRM_IOCTL_GEM_CLOSE, &gemClose);
        }
    }
    m_importedFbs.clear();
}

// ── 释放所有 DRM 资源 ────────────────────────────────────────
void DrmPlanePresenter::releaseHandles()
{
    disablePlane();      // 先关闭 plane（提交空 FB）
    releaseImportedFbs(); // 注销所有 DRM FB + GEM handle

    m_ready    = false;
    m_planeId  = 0;
    m_crtcId   = 0;
    m_connectorId = 0;
    m_crtcIds.clear();
    m_rejectedPlaneIds.clear();

    if (m_drmFd >= 0) {
        ::close(m_drmFd);
        m_drmFd = -1;
    }
}
