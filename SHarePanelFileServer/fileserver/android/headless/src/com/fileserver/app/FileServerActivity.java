package com.fileserver.app;

import android.os.Bundle;

import org.qtproject.qt5.android.bindings.QtActivity;

/**
 * 无界面版本的服务载体：native main() 在它的进程里监听。
 * 界面一就绪就退到后台，不展示 Qt 窗口。
 */
public class FileServerActivity extends QtActivity
{
    @Override
    public void onCreate(Bundle savedInstanceState)
    {
        super.onCreate(savedInstanceState);
    }

    @Override
    protected void onResume()
    {
        super.onResume();
        moveTaskToBack(true);
    }
}
