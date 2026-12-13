package org.qtproject.example.sharepanel_node;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

import androidx.core.app.NotificationCompat;

public class HeadlessService extends Service {
    private static final String TAG = "SharePanelHeadless";
    private static final String CHANNEL_ID = "sharepanel-headless";

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        startForegroundNotification();

        final Intent activity = new Intent(this,
                org.qtproject.qt.android.bindings.QtActivity.class);
        activity.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            startActivity(activity);
        } catch (Exception e) {
            Log.e(TAG, "start headless QtActivity failed", e);
        }

        stopSelf(startId);
        return START_NOT_STICKY;
    }

    private void startForegroundNotification() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            final NotificationManager manager =
                    (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            if (manager != null && manager.getNotificationChannel(CHANNEL_ID) == null) {
                final NotificationChannel channel = new NotificationChannel(
                        CHANNEL_ID, "SharePanel background client",
                        NotificationManager.IMPORTANCE_LOW);
                channel.setDescription("Starts the headless SharePanel client process");
                manager.createNotificationChannel(channel);
            }
        }

        final Notification notification = new NotificationCompat.Builder(this, CHANNEL_ID)
                .setSmallIcon(android.R.drawable.ic_dialog_info)
                .setContentTitle("SharePanel")
                .setContentText("Starting background client")
                .setCategory(Notification.CATEGORY_SERVICE)
                .setOngoing(true)
                .setPriority(NotificationCompat.PRIORITY_LOW)
                .build();

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            startForeground(1, notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
        } else {
            startForeground(1, notification);
        }
    }
}
