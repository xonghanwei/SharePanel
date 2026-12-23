package com.fileserver.app;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

/**
 * 保活看门狗：周期性检查本机端口，发现服务被 ROM 清理就重新拉起，
 * 并续约下一次闹钟（一次性闹钟，避免 setRepeating 在 Doze 下失效）。
 */
public class WatchdogReceiver extends BroadcastReceiver
{
    @Override
    public void onReceive(Context context, Intent intent)
    {
        ServerLauncher.startFromBackground(context);
    }
}
