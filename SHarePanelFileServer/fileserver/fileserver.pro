QT += core network websockets

# 桌面端：纯 headless CLI 文件服务器，不需要 GUI
# Android 端：需要 platform 插件才能被 androiddeployqt 打包进 APK，
#             所以不能 QT -= gui；改用默认 Qt 套件（含 gui + androidextras），
#             然后在 C++ 里不创建 QApplication 实例即可。
android {
    QT += androidextras
} else {
    QT -= gui
}

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = FileServer

# 构建产物目录（DESTDIR）按目标平台分流。
# Android 需要支持「有界面/无界面」两套工程与多个 ABI：用构建脚本传入的
# VARIANT_TAG / ABI_TAG 隔离子目录，互不覆盖。
android {
    isEmpty(VARIANT_TAG): VARIANT_TAG = ui
    isEmpty(ABI_TAG): ABI_TAG = $$ANDROID_TARGET_ARCH
    isEmpty(ABI_TAG): ABI_TAG = default
    DESTDIR = $$PWD/../build/android-$$VARIANT_TAG-$$ABI_TAG
} else {
    DESTDIR = $$PWD/../bin
}

# 构建产物目录按目标平台分流，避免 Windows/Linux/Android 互相覆盖。
android: BUILD_SUBDIR = android-$$VARIANT_TAG-$$ABI_TAG
else: win32: BUILD_SUBDIR = windows
else: unix: BUILD_SUBDIR = linux
else: BUILD_SUBDIR = unknown

OBJECTS_DIR = $$PWD/../build/$$BUILD_SUBDIR/obj
MOC_DIR = $$PWD/../build/$$BUILD_SUBDIR/moc

# Android 打包资源目录（AndroidManifest.xml / res / src）。
# 有界面与无界面是两套独立的工程目录，构建脚本通过 ANDROID_PACKAGE_SOURCE_DIR 选择；
# 直接用 Qt Creator 打开时默认有界面版本。
android {
    isEmpty(ANDROID_PACKAGE_SOURCE_DIR): ANDROID_PACKAGE_SOURCE_DIR = $$PWD/android/ui
}

INCLUDEPATH += $$PWD/src
INCLUDEPATH += $$PWD/../include

# SharePanelClientSdk 文件传输组件（TcpFrame + FileTransferCodec + FileBlockCodec）。
# 默认指向同级 SHarePanelClient；可通过 qmake 变量覆盖：
#   qmake fileserver.pro SHAREPANEL_CLIENT_SDK_ROOT=<sdk 根目录，含 include/ 与 lib/>
isEmpty(SHAREPANEL_CLIENT_SDK_ROOT): SHAREPANEL_CLIENT_SDK_ROOT = $$PWD/../../SHarePanelClient
exists($$SHAREPANEL_CLIENT_SDK_ROOT/build/libSharePanelClientSdk.a) {
    SHAREPANEL_CLIENT_LIB_DIR = $$SHAREPANEL_CLIENT_SDK_ROOT/build
} else: exists($$SHAREPANEL_CLIENT_SDK_ROOT/dist-qt6/lib/libSharePanelClientSdk.a) {
    SHAREPANEL_CLIENT_LIB_DIR = $$SHAREPANEL_CLIENT_SDK_ROOT/dist-qt6/lib
} else: exists($$SHAREPANEL_CLIENT_SDK_ROOT/lib/libSharePanelClientSdk.a) {
    SHAREPANEL_CLIENT_LIB_DIR = $$SHAREPANEL_CLIENT_SDK_ROOT/lib
} else {
    SHAREPANEL_CLIENT_LIB_DIR = $$SHAREPANEL_CLIENT_SDK_ROOT
}
INCLUDEPATH += $$SHAREPANEL_CLIENT_SDK_ROOT/include
LIBS += -L$$SHAREPANEL_CLIENT_LIB_DIR -lSharePanelClientSdk
PRE_TARGETDEPS += $$SHAREPANEL_CLIENT_LIB_DIR/libSharePanelClientSdk.a

# P4 可选 Drogon 并行 Web 栈：qmake 传 SP_ENABLE_DROGON_WEB=1 启用（仅 Linux 生产）。
# 默认关闭，Windows / Android / RK3576 构建不依赖 Drogon。
isEmpty(SP_ENABLE_DROGON_WEB): SP_ENABLE_DROGON_WEB = 0
equals(SP_ENABLE_DROGON_WEB, 1) {
    DEFINES += SP_ENABLE_DROGON_WEB=1
    INCLUDEPATH += $$PWD/../include $$PWD/../../SHarePanelServer/include /usr/include/drogon /usr/include/trantor /usr/include/jsoncpp
    LIBS += -ldrogon -ltrantor -ljsoncpp
}

win32: LIBS += -lws2_32 -ladvapi32 -lwbemuuid -lole32 -loleaut32

SOURCES += \
    src/main.cpp \
    src/autostart.cpp \
    src/protocol.cpp \
    src/fileservice.cpp \
    src/log.cpp \
    src/filelockregistry.cpp \
    src/clioptions.cpp \
    src/servercore.cpp \
    src/httpserver.cpp \
    src/inbound_session.cpp \
    src/sdk_transport.cpp \
    src/taskplanner.cpp \
    src/outbound_task.cpp \
    src/fileindex.cpp \
    src/ratelimiter.cpp \
    src/ftpclient.cpp \
    src/quotastate.cpp \
    src/nodeconfig.cpp \
    src/discovery.cpp \
    src/seedmaintainer.cpp \
    src/transfermanager.cpp \
    src/cloudprotocol.cpp \
    src/cloudspool.cpp \
    src/cloudclient.cpp \
    src/cloudoptions.cpp \
    src/cloudmqttclient.cpp \
    src/cloudlink.cpp \
    src/distchunk.cpp \
    src/disttask.cpp \
    src/distreceiver.cpp \
    src/distmanager.cpp

HEADERS += \
    src/autostart.h \
    src/protocol.h \
    src/fileservice.h \
    src/log.h \
    src/filelockregistry.h \
    src/clioptions.h \
    src/serverconfig.h \
    src/servercore.h \
    src/httpserver.h \
    src/inbound_session.h \
    src/sdk_transport.h \
    src/taskplanner.h \
    src/outbound_task.h \
    src/fileindex.h \
    src/ratelimiter.h \
    src/ftpclient.h \
    src/quotastate.h \
    src/nodeconfig.h \
    src/discovery.h \
    src/seedmaintainer.h \
    src/cloudprotocol.h \
    src/cloudspool.h \
    src/cloudclient.h \
    src/cloudoptions.h \
    src/cloudmqttclient.h \
    src/cloudlink.h \
    src/distchunk.h \
    src/disttask.h \
    src/distreceiver.h \
    src/distmanager.h \
    src/transfermanager.h \
    src/webui.h
