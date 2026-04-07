# g++ (Ubuntu 11.4.0-1ubuntu1~22.04) 11.4.0
# gcc (Ubuntu 11.4.0-1ubuntu1~22.04) 11.4.0
# qt 5.15.8

# 定义版本号变量
VERSION_MAJOR = 0
VERSION_MINOR = 2
VERSION_PATCH = 0

# 构建完整版本号
VERSION = $${VERSION_MAJOR}.$${VERSION_MINOR}.$${VERSION_PATCH}

# 设置目标文件名
TARGET = SA10H-48G-V04_V$${VERSION}

# 编译配置
CONFIG += c++11   # 启用C++11标准特性

# Qt模块依赖声明
QT += quick quickcontrols2       # 引入Qt Quick模块，用于QML界面开发
QT += gui          # QImage 支持（GpuShaderProcessor 内部使用）

# 交叉编译 sysroot（可通过 qmake 命令行覆盖）
isEmpty(PROJECT_SYSROOT) {
    PROJECT_SYSROOT = $$QMAKE_SYSROOT
}
isEmpty(PROJECT_SYSROOT) {
    PROJECT_SYSROOT = /root/SA/RK3568-SA/buildroot/output/rockchip_rk3568/host/aarch64-buildroot-linux-gnu/sysroot
}

INCLUDEPATH += $$PROJECT_SYSROOT/usr/include
INCLUDEPATH += $$PROJECT_SYSROOT/usr/include/libdrm

QMAKE_CFLAGS   += --sysroot=$$PROJECT_SYSROOT
QMAKE_CXXFLAGS += --sysroot=$$PROJECT_SYSROOT
QMAKE_LFLAGS   += --sysroot=$$PROJECT_SYSROOT
QMAKE_LFLAGS   += -Wl,-rpath-link,$$PROJECT_SYSROOT/usr/lib

LIBS += -L$$PROJECT_SYSROOT/usr/lib
LIBS += -lEGL -lGLESv2 -ldrm

# C++源文件
SOURCES += \
    main.cpp \
    src/hardware/GpuShaderProcessor.cpp \
    src/managers/ScreenshotTestManager.cpp \
    src/managers/VideoDmabufItem.cpp

# 项目头文件
HEADERS += \
    src/hardware/GpuShaderProcessor.h \
    src/managers/ScreenshotTestManager.h \
    src/managers/VideoDmabufItem.h


# 项目资源文件
RESOURCES += qml.qrc          # 包含QML界面文件的资源文件
             