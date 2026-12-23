package com.fileserver.app;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Environment;

import java.io.File;

/**
 * 有界面版本的服务启动入口：拉起承载 native main() 的 QtActivity，并启动前台保活服务。
 *
 * native main() 只能启动一次——重复启动会二次监听同一端口并失败，
 * 因此用进程内的 sLaunched 标记保证幂等。
 */
final class ServerLauncher
{
    static final int LISTEN_PORT = 9600;
    static final int HTTP_PORT = 9601;
    static final String SHARED_DIR_NAME = "FileServer";
    /** Qt 的 QtLoader 读取该 extra，按 \t 拆分后传给 native main()。 */
    static final String LAUNCH_ARGUMENTS = "applicationArguments";

    private static boolean sLaunched = false;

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

    /**
     * 拉起承载 native main() 的 QtActivity，并启动前台保活服务。
     *
     * @return 本次是否真的发起了启动；已经启动过返回 false
     */
    static boolean startServerIfNeeded(Activity activity)
    {
        if (sLaunched)
            return false;
        sLaunched = true;

        Intent qt = new Intent(activity, FileServerActivity.class);
        qt.putExtra(LAUNCH_ARGUMENTS,
                "--listen-port\t" + LISTEN_PORT + "\t--http-port\t" + HTTP_PORT
                        + "\t--store-dir\t" + resolveStoreDir(activity));
        activity.startActivity(qt);
        startKeepAlive(activity);
        return true;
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
        }
    }
}
