QT += core network

CONFIG += console c++17
CONFIG -= app_bundle gui

TEMPLATE = app
TARGET = FileServerCloud

DESTDIR = $$PWD/../../bin

win32: BUILD_SUBDIR = windows
else: unix: BUILD_SUBDIR = linux
else: BUILD_SUBDIR = unknown

OBJECTS_DIR = $$PWD/../../build/cloud-$$BUILD_SUBDIR/obj
MOC_DIR = $$PWD/../../build/cloud-$$BUILD_SUBDIR/moc

INCLUDEPATH += $$PWD $$PWD/../src

win32: LIBS += -lws2_32 -ladvapi32

SOURCES += \
    main.cpp \
    cloudconfig.cpp \
    relayserver.cpp \
    mqttserver.cpp \
    spoolstore.cpp \
    spoolapi.cpp \
    metadb.cpp \
    ../src/cloudprotocol.cpp \
    ../src/protocol.cpp \
    ../src/log.cpp

HEADERS += \
    cloudconfig.h \
    relayserver.h \
    mqttserver.h \
    spoolstore.h \
    spoolapi.h \
    metadb.h \
    ../src/cloudprotocol.h \
    ../src/protocol.h \
    ../src/log.h
