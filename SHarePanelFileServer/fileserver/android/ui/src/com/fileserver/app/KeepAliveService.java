package com.fileserver.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.os.Build;
import android.os.IBinder;

/**
 * 前台服务：不承载业务，只把进程钉在「前台服务」优先级。
 * 没有它时，切到浏览器后系统会把进程当缓存应用冻结，HTTP 端口不再响应。
 *
 * 无界面启动时，这条常驻通知是唯一的可见入口：点击或「打开面板」可进入 MainActivity。
 */
public class KeepAliveService extends Service
{
    private static final String CHANNEL_ID = "fileserver";
    private static final int NOTIFICATION_ID = 1;

    @Override
    public void onCreate()
    {
        super.onCreate();
        if (Build.VERSION.SDK_INT >= 26) {
            NotificationManager manager =
                    (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
            if (manager != null) {
                NotificationChannel channel = new NotificationChannel(CHANNEL_ID, "文件服务",
                        NotificationManager.IMPORTANCE_LOW);
                channel.setDescription("保持文件服务器在后台运行");
                manager.createNotificationChannel(channel);
            }
        }

        Intent panel = new Intent(this, MainActivity.class);
        panel.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT);
        int flags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 23)
            flags |= PendingIntent.FLAG_IMMUTABLE;
        PendingIntent openPanel = PendingIntent.getActivity(this, 0, panel, flags);

        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        Notification notification = builder
                .setContentTitle("文件服务运行中")
                .setContentText("浏览器可访问手机上的文件服务器")
                .setSmallIcon(android.R.drawable.stat_sys_upload)
                .setContentIntent(openPanel)
                .addAction(0, "打开面板", openPanel)
                .setOngoing(true)
                .build();
        startForeground(NOTIFICATION_ID, notification);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId)
    {
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent)
    {
        return null;
    }
}
