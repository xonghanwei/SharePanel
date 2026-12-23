QT += core network
QT -= gui

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = P28CloudUnitTest

DESTDIR = $$PWD/bin
OBJECTS_DIR = $$PWD/.build/p28cloudobj
MOC_DIR = $$PWD/.build/p28cloudmoc

INCLUDEPATH += $$PWD/../src $$PWD/../cloud

# 云服务器侧单元测试：云端运行参数（CloudConfig）默认值与命令行解析、
# MQTT 接入服务（CONNECT/SUBSCRIBE/PINGREQ、转发计量、心跳校验与会话清理、
# 负荷保护、并发上限、用户名密码鉴权）。
SOURCES += \
    p28cloudunittest.cpp \
    ../cloud/mqttserver.cpp \
    ../cloud/cloudconfig.cpp \
    ../src/log.cpp

HEADERS += \
    ../cloud/mqttserver.h \
    ../cloud/cloudconfig.h \
    ../src/log.h
