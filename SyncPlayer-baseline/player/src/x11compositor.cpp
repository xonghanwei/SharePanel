// X11 合成管理器探测：独立编译单元，避免 Xlib 宏（KeyPress 等）污染 Qt 头文件。
#include <QtGlobal>

#if defined(SP_HAVE_X11)
#include <X11/Xlib.h>
#endif

bool spX11CompositorRunning()
{
#if defined(SP_HAVE_X11)
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return false;
    }
    const Atom selection = XInternAtom(display, "_NET_WM_CM_S0", True);
    const bool running =
        selection != None && XGetSelectionOwner(display, selection) != None;
    XCloseDisplay(display);
    return running;
#else
    return true;
#endif
}
