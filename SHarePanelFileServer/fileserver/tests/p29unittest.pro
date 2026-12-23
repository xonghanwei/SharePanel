QT += core
QT -= gui network

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = P29UnitTest

DESTDIR = $$PWD/bin
OBJECTS_DIR = $$PWD/.build/p29obj
MOC_DIR = $$PWD/.build/p29moc

INCLUDEPATH += $$PWD/../src

# 文件分发单元测试：分片规则/报文编解码、清单与任务状态机、接收端位图/去重/
# 缺片 NACK/哈希校验/原子提交/路径沙箱。
SOURCES += \
    p29unittest.cpp \
    ../src/distchunk.cpp \
    ../src/disttask.cpp \
    ../src/distreceiver.cpp \
    ../src/protocol.cpp

HEADERS += \
    ../src/distchunk.h \
    ../src/disttask.h \
    ../src/distreceiver.h \
    ../src/protocol.h
