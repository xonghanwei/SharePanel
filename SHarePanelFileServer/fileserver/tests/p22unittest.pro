QT += core network
QT -= gui

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = P22UnitTest

DESTDIR = $$PWD/bin
OBJECTS_DIR = $$PWD/.build/p22obj
MOC_DIR = $$PWD/.build/p22moc

INCLUDEPATH += $$PWD/../src

SOURCES += \
    p22unittest.cpp \
    ../src/ftpclient.cpp \
    ../src/clioptions.cpp \
    ../src/quotastate.cpp \
    ../src/protocol.cpp

HEADERS += \
    ../src/ftpclient.h \
    ../src/clioptions.h \
    ../src/quotastate.h \
    ../src/ratelimiter.h \
    ../src/protocol.h
