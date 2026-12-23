package com.fileserver.app;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;

/**
 * 无界面版本唯一的启动图标：申请存储权限与电池优化豁免后拉起后台服务，然后立即退出。
 * 之后的开机自启动由 BootReceiver + 前台服务负责，用户不需要再点开界面。
 */
public class HeadlessActivity extends Activity
{
    private static final int REQUEST_STORAGE = 1;
    private static final String PREFS = "fileserver";
    private static final String KEY_BATTERY_ASKED = "battery_asked";

    @Override
    protected void onCreate(Bundle savedInstanceState)
    {
        super.onCreate(savedInstanceState);

        if (ServerLauncher.needPermission(this)) {
            requestPermissions(new String[] {Manifest.permission.WRITE_EXTERNAL_STORAGE,
                            Manifest.permission.READ_EXTERNAL_STORAGE},
                    REQUEST_STORAGE);
        } else {
            launch();
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults)
    {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQUEST_STORAGE)
            launch();
    }

    private void launch()
    {
        // 拒绝授权时服务仍会启动，store-dir 回退到应用私有目录（见 AndroidManifest 的参数）。
        ServerLauncher.startFromBackground(this);
        requestBatteryExemption(this);
        finish();
    }

    /** 引导用户把本应用加入「不优化电池」白名单，降低被系统杀后台的概率。 */
    private void requestBatteryExemption(Context context)
    {
        if (Build.VERSION.SDK_INT < 23)
            return;

        SharedPreferences prefs = context.getSharedPreferences(PREFS, MODE_PRIVATE);
        if (prefs.getBoolean(KEY_BATTERY_ASKED, false))
            return;
        prefs.edit().putBoolean(KEY_BATTERY_ASKED, true).apply();

        try {
            Intent intent = new Intent();
            intent.setAction(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS);
            intent.setData(Uri.parse("package:" + getPackageName()));
            startActivity(intent);
        } catch (Exception ignored) {
            try {
                startActivity(new Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS));
            } catch (Exception ignoredToo) {
            }
        }
    }
}
