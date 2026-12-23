package com.fileserver.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.Build;
import android.os.IBinder;

import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.util.Collections;

/**
 * 前台服务：不承载业务，只把进程钉在「前台服务」优先级。
 * 没有它时，切到浏览器/锁屏后系统会把进程当缓存应用冻结，HTTP 端口不再响应。
 *
 * 同时负责：拉起承载 native main() 的 ServerService、安排保活看门狗。
 * 无界面版本没有面板可打开，通知常驻展示当前的访问地址与运行状态。
 */
public class KeepAliveService extends Service
{
    private static final String CHANNEL_ID = "fileserver";
    private static final int NOTIFICATION_ID = 1;

    @Override
    public void onCreate()
    {
        super.onCreate();
        ensureChannel();

        // 先发不含网络查询的占位通知，保证 5 秒内完成 startForeground。
        // 个别 ROM（如荣耀）上 NetworkInterface 枚举可能长时间阻塞主线程，
        // 若放在 startForeground 之前会让系统判定「服务启动无响应」。
        startForeground(NOTIFICATION_ID, buildNotification("文件服务运行中 · 正在获取地址…"));

        ServerLauncher.ensureServer(this);
        ServerLauncher.scheduleWatchdog(this);

        final Context self = this;
        new Thread(new Runnable() {
            @Override
            public void run()
            {
                String address = "http://" + localIpv4() + ":" + ServerLauncher.HTTP_PORT + "/";
                String text = ServerLauncher.isServerAlive()
                        ? address + " · 开机自启已启用"
                        : address + " · 服务启动中";
                NotificationManager manager =
                        (NotificationManager) self.getSystemService(NOTIFICATION_SERVICE);
                if (manager != null)
                    manager.notify(NOTIFICATION_ID, buildNotification(text));
            }
        }, "fs-notify").start();
    }

    private void ensureChannel()
    {
        if (Build.VERSION.SDK_INT < 26)
            return;
        NotificationManager manager = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (manager == null)
            return;
        NotificationChannel channel = new NotificationChannel(CHANNEL_ID, "文件服务",
                NotificationManager.IMPORTANCE_LOW);
        channel.setDescription("保持文件服务器在后台运行");
        manager.createNotificationChannel(channel);
    }

    private Notification buildNotification(String text)
    {
        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        return builder
                .setContentTitle("文件服务运行中")
                .setContentText(text)
                .setSmallIcon(android.R.drawable.stat_sys_upload)
                .setOngoing(true)
                .build();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId)
    {
        // 从最近任务划掉后仍要活着：再次确认服务宿主与看门狗。
        ServerLauncher.ensureServer(this);
        ServerLauncher.scheduleWatchdog(this);
        return START_STICKY;
    }

    @Override
    public void onTaskRemoved(Intent rootIntent)
    {
        ServerLauncher.scheduleWatchdog(this);
        super.onTaskRemoved(rootIntent);
    }

    @Override
    public IBinder onBind(Intent intent)
    {
        return null;
    }

    /** 取本机局域网 IPv4（跳过回环），失败时回退到 127.0.0.1。 */
    private String localIpv4()
    {
        try {
            for (NetworkInterface nif : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                if (!nif.isUp() || nif.isLoopback())
                    continue;
                for (InetAddress address : Collections.list(nif.getInetAddresses())) {
                    if (address instanceof Inet4Address && !address.isLoopbackAddress())
                        return address.getHostAddress();
                }
            }
        } catch (Exception ignored) {
        }
        return "127.0.0.1";
    }
}
