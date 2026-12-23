package com.fileserver.app;

import android.Manifest;
import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.NetworkInterface;
import java.net.Socket;
import java.util.Collections;
import java.util.List;

/**
 * 测试用界面 + 服务入口。
 *
 * 启动顺序：
 *   1. 申请共享存储权限（拒绝则回退到应用私有目录）；
 *   2. 拉起 QtActivity —— 它承载 native main()，服务在里面监听；
 *   3. 把本界面重新提到前台，QtActivity 留在任务栈里继续跑服务。
 *
 * 页面只做展示：状态 / 访问地址 / 存储目录 / 文件数，外加刷新与复制地址。
 */
public class MainActivity extends Activity
{
    private static final int REQUEST_STORAGE = 1;

    private TextView mStatus;
    private TextView mAddress;
    private TextView mStore;
    private TextView mFiles;
    private int mProbeTries = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState)
    {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);

        mStatus = (TextView) findViewById(R.id.status);
        mAddress = (TextView) findViewById(R.id.address);
        mStore = (TextView) findViewById(R.id.store);
        mFiles = (TextView) findViewById(R.id.files);

        findViewById(R.id.refresh).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                refreshStatus();
            }
        });
        findViewById(R.id.copy).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                copyAddress();
            }
        });
        findViewById(R.id.testConsole).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                startActivity(new Intent(MainActivity.this, TestConsoleActivity.class));
            }
        });

        if (ServerLauncher.needPermission(this))
            requestPermissions(new String[] {Manifest.permission.WRITE_EXTERNAL_STORAGE,
                            Manifest.permission.READ_EXTERNAL_STORAGE},
                    REQUEST_STORAGE);
        else
            startServerIfNeeded();

        refreshStatus();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults)
    {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQUEST_STORAGE)
            startServerIfNeeded();
        refreshStatus();
    }

    private boolean needPermission()
    {
        return Build.VERSION.SDK_INT >= 23
                && checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                        != PackageManager.PERMISSION_GRANTED;
    }

    private void startServerIfNeeded()
    {
        // 与服务启动入口共用 ServerLauncher，保证 native main() 只启动一次。
        if (!ServerLauncher.startServerIfNeeded(this))
            return;

        // 服务是异步起来的，启动后短时间内多探几次，避免一直显示"未运行"。
        mProbeTries = 0;
        probeOnce();
    }

    private final Runnable mProbeRunnable = new Runnable() {
        @Override
        public void run() {
            probeOnce();
        }
    };

    private void probeOnce()
    {
        refreshStatus();
        if (mProbeTries++ < 7)
            mStatus.postDelayed(mProbeRunnable, 700);
    }

    private void refreshStatus()
    {
        final String storeDir = ServerLauncher.resolveStoreDir(this);
        mStore.setText("存储目录：\n" + storeDir);
        mFiles.setText("文件数：" + countFiles(storeDir));

        final String address = deviceAddress() + ":" + ServerLauncher.LISTEN_PORT;
        mAddress.setText("协议地址：\n" + address + "\n网页地址（浏览器打开）：\nhttp://"
                + deviceAddress() + ":" + ServerLauncher.HTTP_PORT + "/");
        mStatus.setText("状态：检测中…");
        mStatus.setTextColor(0xFFB0BEC5);

        new Thread(new Runnable() {
            @Override
            public void run() {
                final boolean listening = isListening();
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        mStatus.setText(listening ? "状态：运行中" : "状态：未运行");
                        mStatus.setTextColor(listening ? 0xFF4CD964 : 0xFFFF6B6B);
                    }
                });
            }
        }).start();
    }

    private void copyAddress()
    {
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        cm.setPrimaryClip(ClipData.newPlainText("FileServer",
                deviceAddress() + ":" + ServerLauncher.LISTEN_PORT + "\nhttp://" + deviceAddress()
                        + ":" + ServerLauncher.HTTP_PORT + "/"));
        Toast.makeText(this, "地址已复制", Toast.LENGTH_SHORT).show();
    }

    private int countFiles(String storeDir)
    {
        File[] files = new File(storeDir).listFiles();
        if (files == null)
            return 0;
        int count = 0;
        for (File f : files) {
            if (!f.getName().startsWith("."))
                ++count;
        }
        return count;
    }

    private boolean isListening()
    {
        Socket socket = new Socket();
        try {
            socket.connect(new InetSocketAddress("127.0.0.1", ServerLauncher.LISTEN_PORT), 500);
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

    private String deviceAddress()
    {
        try {
            List<NetworkInterface> interfaces = Collections.list(NetworkInterface.getNetworkInterfaces());
            for (NetworkInterface nif : interfaces) {
                if (!nif.isUp() || nif.isLoopback())
                    continue;
                for (InetAddress addr : Collections.list(nif.getInetAddresses())) {
                    if (addr instanceof Inet4Address && !addr.isLoopbackAddress())
                        return addr.getHostAddress();
                }
            }
        } catch (Exception ignored) {
        }
        return "127.0.0.1";
    }
}
