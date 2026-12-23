package com.fileserver.app;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.View;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * 独立的测试控制台：不依赖 Qt 界面，直接用协议 v3 连服务端做端到端验证。
 * 所有网络操作在单线程池里串行执行，避免同一 socket 上的帧交错。
 */
public class TestConsoleActivity extends Activity
{
    private static final int REQ_PICK_FILE = 1001;
    /** 本地文件列表最多展示的条目数，避免目录巨大时界面卡住。 */
    private static final int MAX_LOCAL_FILES = 50;

    private interface Task
    {
        String run() throws Exception;
    }

    /** 单次网络操作；失败后由 retryOnce 重连再试。 */
    private interface Op
    {
        String call() throws Exception;
    }

    /** 本地文件列表的一行。 */
    private static final class LocalFile
    {
        final String name;
        final long size;
        final File file;

        LocalFile(File file)
        {
            this.file = file;
            this.name = file.getName();
            this.size = file.length();
        }
    }

    private final FileClient mClient = new FileClient();
    private final ExecutorService mWorker = Executors.newSingleThreadExecutor();
    private final StringBuilder mLog = new StringBuilder();

    private EditText mHost;
    private EditText mPort;
    private EditText mLocalDir;
    private EditText mRemotePath;
    private LinearLayout mLocalList;
    private TextView mStatus;
    private LinearLayout mFiles;
    private TextView mLogView;
    private ProgressBar mProgress;
    // 上传速度/剩余时间统计（worker 线程按 500ms 采样，UI 线程只读快照）
    private long mSampleMs;
    private long mSampleDone;
    private double mSpeedBps;
    private String mLastHost;
    private int mLastPort;

    /** 上传进度回调（在 worker 线程触发，内部切回 UI 线程）。 */
    private final FileClient.Progress mUploadProgress = new FileClient.Progress() {
        @Override
        public void onProgress(long done, long total)
        {
            updateProgress(done, total);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState)
    {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_test_console);

        mHost = (EditText) findViewById(R.id.host);
        mPort = (EditText) findViewById(R.id.port);
        mLocalDir = (EditText) findViewById(R.id.localDir);
        mRemotePath = (EditText) findViewById(R.id.remotePath);
        mLocalList = (LinearLayout) findViewById(R.id.localList);
        mStatus = (TextView) findViewById(R.id.status);
        mFiles = (LinearLayout) findViewById(R.id.files);
        mLogView = (TextView) findViewById(R.id.log);
        mProgress = (ProgressBar) findViewById(R.id.progress);

        findViewById(R.id.connect).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doConnect();
            }
        });
        findViewById(R.id.hello).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doHello();
            }
        });
        findViewById(R.id.disconnect).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doDisconnect();
            }
        });
        findViewById(R.id.list).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doList();
            }
        });
        findViewById(R.id.upload).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doUpload();
            }
        });
        findViewById(R.id.pick).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                pickFile();
            }
        });
        findViewById(R.id.scanLocal).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                scanLocal();
            }
        });
        findViewById(R.id.download).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doDownload();
            }
        });
        findViewById(R.id.delete).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doDelete();
            }
        });
        findViewById(R.id.rmdir).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                doRmdir();
            }
        });
        findViewById(R.id.clear).setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                mLog.setLength(0);
                mLogView.setText("");
            }
        });
    }

    @Override
    protected void onDestroy()
    {
        mWorker.shutdownNow();
        mClient.close();
        super.onDestroy();
    }

    private void doConnect()
    {
        final String host = mHost.getText().toString().trim();
        final int port;
        try {
            port = Integer.parseInt(mPort.getText().toString().trim());
        } catch (NumberFormatException e) {
            setStatus("端口不合法", true);
            return;
        }
        if (TextUtils.isEmpty(host)) {
            setStatus("host 不能为空", true);
            return;
        }
        submit("连接", new Task() {
            @Override
            public String run() throws Exception {
                mClient.connect(host, port);
                mLastHost = host;
                mLastPort = port;
                appendLog("TCP 已连接 " + host + ":" + port);
                return mClient.hello();
            }
        });
    }

    private void doHello()
    {
        submit("握手", new Task() {
            @Override
            public String run() throws Exception {
                requireConnected();
                return mClient.hello();
            }
        });
    }

    private void doDisconnect()
    {
        submit("断开", new Task() {
            @Override
            public String run() throws Exception {
                mClient.close();
                return "已关闭连接";
            }
        });
    }

    private void doList()
    {
        submit("列目录", new Task() {
            @Override
            public String run() throws Exception {
                List<FileClient.Entry> entries = fetchList();
                updateFiles(entries);
                return "共 " + entries.size() + " 项";
            }
        });
    }

    /** 下载远端路径到本地目录。 */
    private void doDownload()
    {
        final String path = mRemotePath.getText().toString().trim();
        if (TextUtils.isEmpty(path)) {
            setStatus("请先填写或点选远端路径", true);
            return;
        }
        submit("下载", new Task() {
            @Override
            public String run() throws Exception {
                File dir = new File(mLocalDir.getText().toString().trim());
                if (!dir.isDirectory() && !dir.mkdirs())
                    throw new IOException("本地目录不可用：" + dir);
                final File target = new File(dir, baseName(path));
                appendLog("下载 " + path + " → " + target);
                String info = retryOnce("下载", new Op() {
                    @Override
                    public String call() throws Exception {
                        return mClient.download(path, target);
                    }
                });
                appendLog("下载完成 " + info);

                updateFiles(fetchList());
                return "已保存 " + target.getName() + "（" + target.length() + " B）";
            }
        });
    }

    private void doDelete()
    {
        final String path = mRemotePath.getText().toString().trim();
        if (TextUtils.isEmpty(path)) {
            setStatus("请先填写或点选远端路径", true);
            return;
        }
        submit("删除", new Task() {
            @Override
            public String run() throws Exception {
                String ok = retryOnce("删除", new Op() {
                    @Override
                    public String call() throws Exception {
                        return mClient.delete(path);
                    }
                });
                appendLog("delete " + path + " → " + ok);
                updateFiles(fetchList());
                return "已删除 " + path;
            }
        });
    }

    private void doRmdir()
    {
        final String path = mRemotePath.getText().toString().trim();
        if (TextUtils.isEmpty(path)) {
            setStatus("请先填写远端目录路径", true);
            return;
        }
        submit("删除目录", new Task() {
            @Override
            public String run() throws Exception {
                String ok = retryOnce("删除目录", new Op() {
                    @Override
                    public String call() throws Exception {
                        return mClient.rmdir(path);
                    }
                });
                appendLog("rmdir " + path + " → " + ok);
                updateFiles(fetchList());
                return "已删除目录 " + path;
            }
        });
    }

    private static String baseName(String path)
    {
        int slash = Math.max(path.lastIndexOf('/'), path.lastIndexOf('\\'));
        return slash >= 0 ? path.substring(slash + 1) : path;
    }

    private void doUpload()
    {
        submit("上传", new Task() {
            @Override
            public String run() throws Exception {
                String stamp = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US)
                        .format(new Date());
                StringBuilder body = new StringBuilder();
                while (body.length() < 2048)
                    body.append("fileserver android test ").append(stamp).append('\n');
                byte[] data = body.toString().getBytes(StandardCharsets.UTF_8);
                String path = "android-test-" + System.currentTimeMillis() + ".txt";
                return uploadAndRefresh(path, data);
            }
        });
    }

    /** 用系统文件选择器（SAF）挑一个本地文件上传。 */
    private void pickFile()
    {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        try {
            startActivityForResult(intent, REQ_PICK_FILE);
            setStatus("请选择要上传的文件", false);
        } catch (Exception e) {
            appendLog("打开文件选择器失败：" + e.getMessage());
            setStatus("打开文件选择器失败", true);
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data)
    {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQ_PICK_FILE)
            return;
        if (resultCode != RESULT_OK || data == null || data.getData() == null) {
            setStatus("未选择文件", true);
            return;
        }
        final Uri uri = data.getData();
        final String name = displayName(uri);
        submit("上传", new Task() {
            @Override
            public String run() throws Exception {
                appendLog("上传所选文件 " + name);
                String ok = retryOnce("上传", new Op() {
                    @Override
                    public String call() throws Exception {
                        startUploadProgress();
                        return mClient.upload(name, new FileClient.StreamSource() {
                            @Override
                            public InputStream open() throws IOException {
                                InputStream in = getContentResolver().openInputStream(uri);
                                if (in == null)
                                    throw new IOException("无法打开所选文件");
                                return in;
                            }
                        }, mUploadProgress);
                    }
                });
                appendLog("服务端返回 " + ok);

                List<FileClient.Entry> entries = fetchList();
                updateFiles(entries);
                return "文件数 " + entries.size();
            }
        });
    }

    /** 上传并在成功后刷新目录列表，返回文件数。 */
    private String uploadAndRefresh(final String path, final byte[] data) throws Exception
    {
        appendLog("上传 " + path + "（" + data.length + " B）");
        String ok = retryOnce("上传", new Op() {
            @Override
            public String call() throws Exception {
                startUploadProgress();
                return mClient.upload(path, data, mUploadProgress);
            }
        });
        appendLog("服务端返回 " + ok);

        List<FileClient.Entry> entries = fetchList();
        updateFiles(entries);
        return "文件数 " + entries.size();
    }

    private void reconnect() throws IOException
    {
        mClient.connect(mLastHost, mLastPort);
        mClient.hello();
    }

    /**
     * 执行一次网络操作；服务端可能在上一轮请求结束后就关闭了连接，
     * 此时本地仍以为连着，所以失败后重连再试一次。
     */
    private String retryOnce(String label, Op op) throws Exception
    {
        requireConnected();
        try {
            return op.call();
        } catch (IOException e) {
            appendLog(label + "失败（" + e.getMessage() + "），重连重试");
            reconnect();
            return op.call();
        }
    }

    /** 扫描本地目录，列出可点击上传的文件。 */
    private void scanLocal()
    {
        final String dirPath = mLocalDir.getText().toString().trim();
        if (TextUtils.isEmpty(dirPath)) {
            setStatus("本地目录不能为空", true);
            return;
        }
        mWorker.execute(new Runnable() {
            @Override
            public void run()
            {
                File dir = new File(dirPath);
                File[] children = dir.listFiles();
                if (children == null) {
                    appendLog("无法读取目录 " + dirPath);
                    setStatus("无法读取目录（权限或路径问题）", true);
                    return;
                }
                List<LocalFile> files = new ArrayList<LocalFile>();
                for (File child : children) {
                    if (files.size() >= MAX_LOCAL_FILES)
                        break;
                    if (child.isFile())
                        files.add(new LocalFile(child));
                }
                Collections.sort(files, new Comparator<LocalFile>() {
                    @Override
                    public int compare(LocalFile a, LocalFile b)
                    {
                        return a.name.compareToIgnoreCase(b.name);
                    }
                });
                appendLog("扫描 " + dirPath + "：文件 " + files.size() + " 个");
                renderLocalFiles(files);
                setStatus("本地文件 " + files.size() + " 个，点击一行上传", false);
            }
        });
    }

    /** 用可点击的文本行重建本地文件列表。 */
    private void renderLocalFiles(final List<LocalFile> files)
    {
        runOnUiThread(new Runnable() {
            @Override
            public void run()
            {
                mLocalList.removeAllViews();
                if (files.isEmpty()) {
                    TextView empty = new TextView(TestConsoleActivity.this);
                    empty.setText("（无文件）");
                    empty.setTextColor(0xFF7A8894);
                    empty.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
                    mLocalList.addView(empty);
                    return;
                }
                for (final LocalFile item : files) {
                    TextView row = new TextView(TestConsoleActivity.this);
                    row.setText(item.name + "    " + item.size + " B");
                    row.setTextColor(0xFFDDE3E8);
                    row.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
                    row.setTypeface(Typeface.MONOSPACE);
                    row.setPadding(8, 20, 8, 20);
                    row.setBackgroundResource(android.R.drawable.list_selector_background);
                    row.setOnClickListener(new View.OnClickListener() {
                        @Override
                        public void onClick(View v) {
                            uploadLocalFile(item);
                        }
                    });
                    mLocalList.addView(row);
                }
            }
        });
    }

    private void uploadLocalFile(final LocalFile item)
    {
        submit("上传", new Task() {
            @Override
            public String run() throws Exception {
                appendLog("上传本地文件 " + item.name + "（" + item.size + " B）");
                String ok = retryOnce("上传", new Op() {
                    @Override
                    public String call() throws Exception {
                        startUploadProgress();
                        return mClient.upload(item.name, item.file, mUploadProgress);
                    }
                });
                appendLog("服务端返回 " + ok);

                List<FileClient.Entry> entries = fetchList();
                updateFiles(entries);
                return "文件数 " + entries.size();
            }
        });
    }

    /** 取 SAF 提供的显示名并去掉路径分隔符，作为远端文件名。 */
    private String displayName(Uri uri)
    {
        String name = null;
        Cursor cursor = null;
        try {
            cursor = getContentResolver().query(uri, null, null, null, null);
            if (cursor != null && cursor.moveToFirst()) {
                int index = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (index >= 0)
                    name = cursor.getString(index);
            }
        } catch (Exception ignored) {
        } finally {
            if (cursor != null)
                cursor.close();
        }
        if (TextUtils.isEmpty(name))
            name = uri.getLastPathSegment();
        if (TextUtils.isEmpty(name))
            return "picked.bin";
        int slash = Math.max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
        if (slash >= 0)
            name = name.substring(slash + 1);
        return TextUtils.isEmpty(name) ? "picked.bin" : name;
    }

    private void requireConnected() throws Exception
    {
        if (mClient.isConnected())
            return;
        // 服务端在 upload 的 ok 之后会关闭连接，这里按上次的地址自动重连并重新握手。
        if (mLastHost == null)
            throw new IllegalStateException("请先点「连接」");
        appendLog("连接已关闭，自动重连 " + mLastHost + ":" + mLastPort);
        mClient.connect(mLastHost, mLastPort);
        mClient.hello();
    }

    /** 列目录；若连接已被服务端关闭，重连一次再试。 */
    private List<FileClient.Entry> fetchList() throws Exception
    {
        requireConnected();
        try {
            return mClient.list(".");
        } catch (IOException e) {
            appendLog("列目录失败（" + e.getMessage() + "），重连重试");
            mClient.connect(mLastHost, mLastPort);
            mClient.hello();
            return mClient.list(".");
        }
    }

    private void submit(final String label, final Task task)
    {
        setStatus(label + "中…", false);
        mWorker.execute(new Runnable() {
            @Override
            public void run()
            {
                try {
                    String result;
                    synchronized (mClient) {
                        result = task.run();
                    }
                    appendLog(label + " OK：" + result);
                    setStatus(label + "成功", false);
                } catch (Exception e) {
                    appendLog(label + " 失败：" + e.getMessage());
                    setStatus(label + "失败：" + e.getMessage(), true);
                } finally {
                    hideUploadProgress();
                }
            }
        });
    }

    /** 上传开始：先显示不确定进度的进度条（SAF 大文件要先算哈希）。 */
    private void startUploadProgress()
    {
        mSampleMs = System.currentTimeMillis();
        mSampleDone = 0;
        mSpeedBps = 0;
        runOnUiThread(new Runnable() {
            @Override
            public void run()
            {
                mProgress.setIndeterminate(true);
                mProgress.setVisibility(View.VISIBLE);
            }
        });
    }

    private void updateProgress(final long done, final long total)
    {
        if (total <= 0)
            return;

        final long now = System.currentTimeMillis();
        final long elapsed = now - mSampleMs;
        if (elapsed >= 500 || done >= total) {
            final double instant = elapsed > 0 ? (done - mSampleDone) * 1000.0 / elapsed : 0;
            if (instant > 0)
                mSpeedBps = mSpeedBps <= 0 ? instant : mSpeedBps * 0.6 + instant * 0.4;
            mSampleMs = now;
            mSampleDone = done;
        }
        final double speed = mSpeedBps;

        runOnUiThread(new Runnable() {
            @Override
            public void run()
            {
                int percent = (int) (done * 100 / total);
                mProgress.setIndeterminate(false);
                mProgress.setProgress(percent);

                StringBuilder text = new StringBuilder();
                text.append("上传中 ").append(percent).append("%（")
                        .append(formatBytes(done)).append(" / ").append(formatBytes(total))
                        .append("）");
                if (speed > 1) {
                    text.append(" · ").append(formatBytes((long) speed)).append("/s");
                    long remain = (long) Math.ceil((total - done) / speed);
                    text.append(" · ").append(formatEta(remain));
                }
                setStatus(text.toString(), false);
            }
        });
    }

    /** 剩余时间：秒级以内直接给秒数，超过 1 分钟给「N 分 M 秒」。 */
    private static String formatEta(long seconds)
    {
        if (seconds <= 0)
            return "即将完成";
        if (seconds < 60)
            return "剩余 " + seconds + " 秒";
        if (seconds < 3600)
            return "剩余 " + (seconds / 60) + " 分 " + (seconds % 60) + " 秒";
        return "剩余 " + (seconds / 3600) + " 小时 " + ((seconds % 3600) / 60) + " 分";
    }

    private void hideUploadProgress()
    {
        mSpeedBps = 0;
        runOnUiThread(new Runnable() {
            @Override
            public void run()
            {
                mProgress.setIndeterminate(false);
                mProgress.setProgress(0);
                mProgress.setVisibility(View.GONE);
            }
        });
    }

    private static String formatBytes(long bytes)
    {
        if (bytes < 1024)
            return bytes + " B";
        if (bytes < 1024 * 1024)
            return String.format(Locale.US, "%.1f KB", bytes / 1024.0);
        return String.format(Locale.US, "%.1f MB", bytes / 1048576.0);
    }

    private void setStatus(final String text, final boolean error)
    {
        runOnUiThread(new Runnable() {
            @Override
            public void run()
            {
                mStatus.setText("状态：" + text);
                mStatus.setTextColor(error ? 0xFFFF6B6B : 0xFF4CD964);
            }
        });
    }

    private void appendLog(final String line)
    {
        runOnUiThread(new Runnable() {
            @Override
            public void run()
            {
                mLog.append(line).append('\n');
                if (mLog.length() > 6000)
                    mLog.delete(0, 3000);
                mLogView.setText(mLog);
            }
        });
    }

    /** 重建目录内容：每行可点击，点击后把路径填进远端路径框。 */
    private void updateFiles(final List<FileClient.Entry> entries)
    {
        runOnUiThread(new Runnable() {
            @Override
            public void run()
            {
                mFiles.removeAllViews();
                if (entries.isEmpty()) {
                    TextView empty = new TextView(TestConsoleActivity.this);
                    empty.setText("（空）");
                    empty.setTextColor(0xFF7A8894);
                    empty.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
                    mFiles.addView(empty);
                    return;
                }
                for (final FileClient.Entry entry : entries) {
                    TextView row = new TextView(TestConsoleActivity.this);
                    row.setText(entry.path + "    " + entry.size + " B");
                    row.setTextColor(0xFFDDE3E8);
                    row.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
                    row.setTypeface(Typeface.MONOSPACE);
                    row.setPadding(8, 16, 8, 16);
                    row.setBackgroundResource(android.R.drawable.list_selector_background);
                    row.setOnClickListener(new View.OnClickListener() {
                        @Override
                        public void onClick(View v) {
                            mRemotePath.setText(entry.path);
                            setStatus("已选中 " + entry.path, false);
                        }
                    });
                    mFiles.addView(row);
                }
            }
        });
    }
}
