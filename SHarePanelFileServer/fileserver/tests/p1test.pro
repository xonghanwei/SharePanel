QT += core
QT -= gui

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = P1Test

DESTDIR = $$PWD/bin
OBJECTS_DIR = $$PWD/.build/obj
MOC_DIR = $$PWD/.build/moc

INCLUDEPATH += $$PWD/../src

SOURCES += \
    p1test.cpp \
    ../src/protocol.cpp \
    ../src/fileservice.cpp \
    ../src/log.cpp

HEADERS += \
    ../src/protocol.h \
    ../src/fileservice.h \
    ../src/log.h
