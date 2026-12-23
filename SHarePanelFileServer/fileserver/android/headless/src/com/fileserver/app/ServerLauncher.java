package com.fileserver.app;

import android.Manifest;
import android.app.AlarmManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Environment;
import android.os.SystemClock;

import java.io.File;
import java.net.InetSocketAddress;
import java.net.Socket;

/**
 * 无界面版本的后台启动入口：
 * - 前台服务（KeepAliveService）负责常驻通知，并把进程钉在前台服务优先级；
 * - 服务宿主（ServerService，继承 QtService）承载 native main()，不需要任何界面；
 * - 开机广播 / 应用更新 / 看门狗闹钟都通过 {@link #startFromBackground(Context)} 拉起。
 */
final class ServerLauncher
{
    static final int LISTEN_PORT = 9600;
    static final int HTTP_PORT = 9601;
    static final String SHARED_DIR_NAME = "FileServer";

    /** 看门狗周期：端口不可用就重新拉起服务，避免被 ROM 清后台后永久掉线 */
    static final long WATCHDOG_INTERVAL_MS = 15 * 60 * 1000L;
    static final String ACTION_WATCHDOG = "com.fileserver.app.WATCHDOG";

    private ServerLauncher()
    {
    }

    static boolean needPermission(Context context)
    {
        return Build.VERSION.SDK_INT >= 23
                && context.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                        != PackageManager.PERMISSION_GRANTED;
    }

    /** 优先共享存储 /sdcard/FileServer，未授权时回退到应用私有目录。 */
    static String resolveStoreDir(Context context)
    {
        if (Build.VERSION.SDK_INT < 23
                || context.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                        == PackageManager.PERMISSION_GRANTED) {
            File shared = new File(Environment.getExternalStorageDirectory(), SHARED_DIR_NAME);
            if (shared.isDirectory() || shared.mkdirs())
                return shared.getAbsolutePath();
        }
        return new File(context.getFilesDir(), "store").getAbsolutePath();
    }

    /** 开机 / 更新 / 看门狗统一入口：先保证前台服务，再（异步）确保服务宿主在跑。 */
    static void startFromBackground(Context context)
    {
        startKeepAlive(context);
        ensureServer(context);
        scheduleWatchdog(context);
    }

    /** 前台服务保活：切到浏览器后进程不会被系统冻结，HTTP 端口继续响应。 */
    static void startKeepAlive(Context context)
    {
        Intent service = new Intent(context, KeepAliveService.class);
        try {
            if (Build.VERSION.SDK_INT >= 26)
                context.startForegroundService(service);
            else
                context.startService(service);
        } catch (Exception ignored) {
            // Android 12+ 在极端后台场景会拒绝启动前台服务，看门狗下次再试。
        }
    }

    /** 异步探测端口后再起服务宿主，避免在主线程做 socket 连接。 */
    static void ensureServer(Context context)
    {
        final Context app = context.getApplicationContext();
        new Thread(new Runnable() {
            @Override
            public void run()
            {
                if (isServerAlive())
                    return;
                try {
                    app.startService(new Intent(app, ServerService.class));
                } catch (Exception ignored) {
                }
            }
        }, "fs-server-start").start();
    }

    /** 端口能连上说明 native main() 已经在监听。 */
    static boolean isServerAlive()
    {
        Socket socket = new Socket();
        try {
            socket.connect(new InetSocketAddress("127.0.0.1", HTTP_PORT), 700);
            return true;
        } catch (Exception e) {
            return false;
        } finally {
            try {
                socket.close();
            } catch (Exception ignored) {
            }
        }
    }

    /** 一次性闹钟，触发时自行续约；Doze 下会被推迟但不丢失。 */
    static void scheduleWatchdog(Context context)
    {
        AlarmManager manager = (AlarmManager) context.getSystemService(Context.ALARM_SERVICE);
        if (manager == null)
            return;
        Intent intent = new Intent(context, WatchdogReceiver.class);
        intent.setAction(ACTION_WATCHDOG);
        int flags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 23)
            flags |= PendingIntent.FLAG_IMMUTABLE;
        PendingIntent pending = PendingIntent.getBroadcast(context, 0, intent, flags);
        manager.set(AlarmManager.ELAPSED_REALTIME,
                SystemClock.elapsedRealtime() + WATCHDOG_INTERVAL_MS, pending);
    }
}
