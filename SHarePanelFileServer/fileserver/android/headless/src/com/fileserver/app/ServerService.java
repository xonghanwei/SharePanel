package com.fileserver.app;

import android.content.Intent;

import org.qtproject.qt5.android.bindings.QtService;

/**
 * 后台服务宿主：继承 QtService，让 native main() 跑在服务上下文里。
 *
 * 为什么不复用 QtActivity：Android 10+ 禁止后台应用启动界面，
 * 开机广播里 startActivity 会静默失败；服务不受这个限制。
 * 启动参数来自 AndroidManifest 里该 service 的 android.app.arguments。
 *
 * 关键点：QtService 的 onCreate() 会同步加载 so 并直接执行 native main()，
 * 那样会把 Android 主线程卡死（桌面弹「应用无响应」）。这里把 Qt 的启动
 * 放到独立线程，onCreate 立即返回，主线程只负责服务生命周期。
 */
public class ServerService extends QtService
{
    private Thread mQtThread;

    @Override
    public void onCreate()
    {
        mQtThread = new Thread(new Runnable() {
            @Override
            public void run()
            {
                ServerService.super.onCreate();
            }
        }, "fs-qt-main");
        mQtThread.start();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId)
    {
        // 被系统杀掉后尽量自动重建，配合 KeepAliveService 与看门狗形成三重保活。
        return START_STICKY;
    }
}
