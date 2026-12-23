package com.fileserver.app;

import android.content.Intent;
import android.os.Bundle;

import org.qtproject.qt5.android.bindings.QtActivity;

/**
 * 有界面版本的服务载体：native main() 在它的进程里监听，
 * 启动后立即把 MainActivity 面板顶到前台。
 */
public class FileServerActivity extends QtActivity
{
    @Override
    public void onCreate(Bundle savedInstanceState)
    {
        super.onCreate(savedInstanceState);

        Intent ui = new Intent(this, MainActivity.class);
        ui.addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT);
        startActivity(ui);
    }
}
