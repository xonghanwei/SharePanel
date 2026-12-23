QT += core network
QT -= gui

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = P28UnitTest

DESTDIR = $$PWD/bin
OBJECTS_DIR = $$PWD/.build/p28obj
MOC_DIR = $$PWD/.build/p28moc

INCLUDEPATH += $$PWD/../src

# 云连接单元测试：配置序列化/脱敏、node.json 持久化、CLI 解析、
# CloudLink 状态机、MQTT 3.1.1 报文（本地假 broker）。
SOURCES += \
    p28unittest.cpp \
    ../src/cloudoptions.cpp \
    ../src/cloudmqttclient.cpp \
    ../src/cloudlink.cpp \
    ../src/cloudclient.cpp \
    ../src/cloudspool.cpp \
    ../src/cloudprotocol.cpp \
    ../src/clioptions.cpp \
    ../src/quotastate.cpp \
    ../src/protocol.cpp \
    ../src/nodeconfig.cpp \
    ../src/fileservice.cpp \
    ../src/log.cpp

HEADERS += \
    ../src/cloudoptions.h \
    ../src/cloudmqttclient.h \
    ../src/cloudlink.h \
    ../src/cloudclient.h \
    ../src/cloudspool.h \
    ../src/cloudprotocol.h \
    ../src/clioptions.h \
    ../src/nodeconfig.h \
    ../src/ratelimiter.h \
    ../src/protocol.h
