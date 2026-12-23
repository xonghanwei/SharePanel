QT += core network widgets

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = FileTransferTool

DESTDIR = $$PWD/../bin
OBJECTS_DIR = $$PWD/../build-ftool/obj
MOC_DIR = $$PWD/../build-ftool/moc

INCLUDEPATH += $$PWD/src

SOURCES += \
    src/main.cpp \
    src/clioptions.cpp \
    src/protocol.cpp \
    src/fileservice.cpp \
    src/transferserver.cpp \
    src/transferclient.cpp \
    src/ui/statuswindow.cpp

HEADERS += \
    src/clioptions.h \
    src/protocol.h \
    src/fileservice.h \
    src/transferserver.h \
    src/transferclient.h \
    src/toolog.h \
    src/ui/statuswindow.h
