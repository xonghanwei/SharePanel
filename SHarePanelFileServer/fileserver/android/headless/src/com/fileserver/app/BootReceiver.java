package com.fileserver.app;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

/**
 * 开机自启动：APK 安装后第一次开机（或应用更新完成）即拉起后台服务，
 * 不需要用户点开界面。
 *
 * 说明：Android 没有「安装完成即运行」的官方能力，首次仍需系统层面触发一次
 * （开机、应用更新或用户点一次图标）；此后由前台服务 + 看门狗维持常驻。
 */
public class BootReceiver extends BroadcastReceiver
{
    @Override
    public void onReceive(Context context, Intent intent)
    {
        if (intent == null)
            return;
        final String action = intent.getAction();
        if (!Intent.ACTION_BOOT_COMPLETED.equals(action)
                && !Intent.ACTION_MY_PACKAGE_REPLACED.equals(action)
                && !"android.intent.action.QUICKBOOT_POWERON".equals(action)
                && !"com.htc.intent.action.QUICKBOOT_POWERON".equals(action))
            return;

        ServerLauncher.startFromBackground(context);
    }
}
