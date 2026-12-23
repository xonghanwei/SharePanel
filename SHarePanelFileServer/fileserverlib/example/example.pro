QT += core network
QT -= gui

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = FileServerLibDemo

DESTDIR = $$PWD/../../bin
win32: BUILD_SUBDIR = windows
else: unix: BUILD_SUBDIR = linux
OBJECTS_DIR = $$PWD/../../build/demo/$$BUILD_SUBDIR/obj
MOC_DIR = $$PWD/../../build/demo/$$BUILD_SUBDIR/moc

INCLUDEPATH += $$PWD/../include
LIBS += -L$$PWD/../../bin -lFileServerLib
win32: LIBS += -lws2_32
# Linux 下把 bin/ 写进运行时搜索路径，示例程序免设 LD_LIBRARY_PATH
unix: QMAKE_RPATHDIR += $$PWD/../../bin

SOURCES += \
    main.cpp
