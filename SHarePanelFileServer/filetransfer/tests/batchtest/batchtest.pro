QT -= gui
QT += core network

CONFIG += console c++17
CONFIG -= app_bundle

TEMPLATE = app
TARGET = BatchTransferTest

DESTDIR = $$PWD/bin
OBJECTS_DIR = $$PWD/.build/obj
MOC_DIR = $$PWD/.build/moc

INCLUDEPATH += $$PWD/../../src

SOURCES += \
    main.cpp \
    ../../src/clioptions.cpp \
    ../../src/protocol.cpp \
    ../../src/fileservice.cpp \
    ../../src/transferserver.cpp \
    ../../src/transferclient.cpp \
    ../../src/batchtransfer.cpp

HEADERS += \
    ../../src/clioptions.h \
    ../../src/protocol.h \
    ../../src/fileservice.h \
    ../../src/transferserver.h \
    ../../src/transferclient.h \
    ../../src/batchtransfer.h \
    ../../src/toolog.h
