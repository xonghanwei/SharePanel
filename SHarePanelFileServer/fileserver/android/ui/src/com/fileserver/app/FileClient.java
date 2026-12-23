package com.fileserver.app;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.UUID;
import java.util.zip.CRC32;

/**
 * 测试用的最小协议客户端（协议 v3）。
 * 控制帧：单行 UTF-8 JSON，\n 结尾；数据帧：一行 JSON 头 + len 字节原始负载。
 * 实现 hello / list / send（上传） / pull（下载） / delete / rmdir。
 */
class FileClient
{
    private static final int PROTOCOL_VERSION = 3;
    /** 单条 data 帧的负载大小：避开 4 MB 上限，同时保证大文件能分多帧发送。 */
    private static final int FRAME_BYTES = 1024 * 1024;

    /** 目录清单条目。 */
    static final class Entry
    {
        final String path;
        final long size;

        Entry(String path, long size)
        {
            this.path = path;
            this.size = size;
        }
    }

    /** 可重复打开的内容源：SAF 的 content:// 需要先算哈希再发送，得读两遍。 */
    interface StreamSource
    {
        InputStream open() throws IOException;
    }

    /** 上传进度回调：done/total 单位为字节，total 未知时为 0。 */
    interface Progress
    {
        void onProgress(long done, long total);
    }

    private Socket mSocket;
    private InputStream mIn;
    private OutputStream mOut;
    /** 对端已关闭：Socket.isConnected() 对已断开的连接仍返回 true，必须自己记。 */
    private boolean mClosedByPeer = false;

    void connect(String host, int port) throws IOException
    {
        close();
        Socket socket = new Socket();
        socket.connect(new InetSocketAddress(host, port), 3000);
        socket.setSoTimeout(8000);
        mSocket = socket;
        mIn = new BufferedInputStream(socket.getInputStream());
        mOut = socket.getOutputStream();
        mClosedByPeer = false;
    }

    void close()
    {
        if (mSocket == null)
            return;
        try {
            mSocket.close();
        } catch (IOException ignored) {
        }
        mSocket = null;
        mIn = null;
        mOut = null;
    }

    boolean isConnected()
    {
        return mSocket != null && mSocket.isConnected() && !mSocket.isClosed() && !mClosedByPeer;
    }

    String hello() throws IOException
    {
        String id = newId();
        JSONObject frame = new JSONObject();
        try {
            frame.put("t", "hello");
            frame.put("v", PROTOCOL_VERSION);
            frame.put("id", id);
            frame.put("auth", false);
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
        sendLine(frame.toString());

        JSONObject response = readObject();
        if (!"hello_ok".equals(response.optString("t")))
            throw new IOException("握手失败：" + response);
        return response.toString();
    }

    /** @param path 相对 store-dir 的目录，"." 表示根 */
    List<Entry> list(String path) throws IOException
    {
        JSONObject request = new JSONObject();
        try {
            request.put("t", "req");
            request.put("v", PROTOCOL_VERSION);
            request.put("id", newId());
            request.put("op", "list");
            request.put("path", path);
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
        sendLine(request.toString());

        List<Entry> entries = new ArrayList<Entry>();
        while (true) {
            JSONObject frame = readObject();
            String type = frame.optString("t");
            if ("entry".equals(type)) {
                entries.add(new Entry(frame.optString("path"), frame.optLong("size")));
            } else if ("list_end".equals(type)) {
                return entries;
            } else if ("error".equals(type)) {
                throw new IOException("服务端错误：" + frame);
            }
        }
    }

    /** 上传内存里的小文件（单帧或按 1 MB 切帧）。 */
    String upload(String path, byte[] data, Progress progress) throws IOException
    {
        return uploadStream(path, data.length, sha256Hex(data),
                            new ByteArrayInputStream(data), progress);
    }

    /** 上传本地文件：先流式算 SHA-256，再按 1 MB 分帧发送，大小不受 4 MB 单帧限制。 */
    String upload(String path, File file, Progress progress) throws IOException
    {
        InputStream in = null;
        try {
            in = new FileInputStream(file);
            return uploadStream(path, file.length(), sha256Hex(file), in, progress);
        } finally {
            closeQuietly(in);
        }
    }

    /**
     * 上传任意可重复打开的内容源（如 SAF 的 content://）。
     * 第一遍统计大小并计算 SHA-256，第二遍流式发送，文件不整体读入内存。
     */
    String upload(String path, StreamSource source, Progress progress) throws IOException
    {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (Exception e) {
            throw new IOException("计算 SHA-256 失败：" + e.getMessage());
        }

        long size = 0;
        InputStream in = source.open();
        try {
            byte[] buffer = new byte[64 * 1024];
            int n;
            while ((n = in.read(buffer)) != -1) {
                digest.update(buffer, 0, n);
                size += n;
            }
        } finally {
            closeQuietly(in);
        }
        if (size == 0)
            throw new IOException("所选内容为空或无法读取");

        in = source.open();
        try {
            return uploadStream(path, size, toHex(digest.digest()), in, progress);
        } finally {
            closeQuietly(in);
        }
    }

    String delete(String path) throws IOException
    {
        return simpleOp("delete", path);
    }

    String rmdir(String path) throws IOException
    {
        return simpleOp("rmdir", path);
    }

    /** 下载远端文件到 target（可覆盖），成功后回 ok，返回服务端 done 帧信息。 */
    String download(String path, File target) throws IOException
    {
        String id = newId();
        JSONObject request = new JSONObject();
        try {
            request.put("t", "req");
            request.put("v", PROTOCOL_VERSION);
            request.put("id", id);
            request.put("op", "pull");
            request.put("path", path);
            request.put("offset", 0);
            request.put("resume", false);
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
        sendLine(request.toString());

        JSONObject ready = readObject();
        if ("error".equals(ready.optString("t")))
            throw new IOException("服务端拒绝：" + ready);
        if (!"ready".equals(ready.optString("t")))
            throw new IOException("预期 ready，收到 " + ready);

        final long size = ready.optLong("size");
        final String sha256 = ready.optString("sha256");

        RandomAccessFile out = new RandomAccessFile(target, "rw");
        try {
            out.setLength(0);
            while (true) {
                JSONObject frame = readObject();
                String type = frame.optString("t");
                if ("data".equals(type)) {
                    final int len = frame.optInt("len");
                    final long offset = frame.optLong("offset");
                    final String crc = frame.optString("crc32");
                    byte[] payload = readFully(len);
                    if (!crc32Hex(payload).equalsIgnoreCase(crc))
                        throw new IOException("数据帧 CRC 校验失败（offset=" + offset + "）");
                    out.seek(offset);
                    out.write(payload);
                } else if ("done".equals(type)) {
                    break;
                } else if ("error".equals(type)) {
                    throw new IOException("下载失败：" + frame);
                }
                // beat 帧用于进度提示，直接跳过。
            }
        } finally {
            out.close();
        }

        final String actual = sha256Hex(target);
        if (!sha256.isEmpty() && !actual.equalsIgnoreCase(sha256))
            throw new IOException("下载后 SHA-256 不匹配");

        JSONObject ok = new JSONObject();
        try {
            ok.put("t", "ok");
            ok.put("id", id);
            ok.put("size", size);
            ok.put("sha256", actual);
            ok.put("skipped", false);
            ok.put("verified", true);
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
        sendLine(ok.toString());
        return "size=" + size + " sha256=" + actual;
    }

    private String simpleOp(String op, String path) throws IOException
    {
        JSONObject request = new JSONObject();
        try {
            request.put("t", "req");
            request.put("v", PROTOCOL_VERSION);
            request.put("id", newId());
            request.put("op", op);
            request.put("path", path);
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
        sendLine(request.toString());

        while (true) {
            JSONObject frame = readObject();
            String type = frame.optString("t");
            if ("ok".equals(type))
                return frame.toString();
            if ("error".equals(type))
                throw new IOException(op + " 失败：" + frame);
            // 其余帧（beat 等）与本操作无关，跳过。
        }
    }

    private String uploadStream(String path, long size, String sha256, InputStream in,
                                Progress progress) throws IOException
    {
        String id = newId();
        long seq = 0;
        int frames = 0;

        JSONObject request = new JSONObject();
        try {
            request.put("t", "req");
            request.put("v", PROTOCOL_VERSION);
            request.put("id", id);
            request.put("op", "send");
            request.put("path", path);
            request.put("size", size);
            request.put("sha256", sha256);
            request.put("offset", 0);
            request.put("resume", false);
            request.put("overwrite", true);
            request.put("chunk", Math.min(FRAME_BYTES, Math.max(1024, size)));
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
        sendLine(request.toString());

        JSONObject ready = readObject();
        if ("error".equals(ready.optString("t")))
            throw new IOException("服务端拒绝：" + ready);
        if (!"ready".equals(ready.optString("t")))
            throw new IOException("预期 ready，收到 " + ready);

        long offset = ready.optLong("offset", 0);
        if (offset != 0)
            throw new IOException("服务端要求从 " + offset + " 续传，测试客户端不支持");

        byte[] buffer = new byte[FRAME_BYTES];
        long position = 0;
        while (position < size) {
            final int want = (int) Math.min(FRAME_BYTES, size - position);
            int filled = 0;
            while (filled < want) {
                int n = in.read(buffer, filled, want - filled);
                if (n < 0)
                    throw new IOException("源文件读取提前结束（" + position + "/" + size + "）");
                filled += n;
            }
            byte[] payload = new byte[want];
            System.arraycopy(buffer, 0, payload, 0, want);

            JSONObject header = new JSONObject();
            try {
                header.put("t", "data");
                header.put("seq", seq++);
                header.put("offset", position);
                header.put("len", want);
                header.put("crc32", crc32Hex(payload));
            } catch (JSONException e) {
                throw new IOException(e.getMessage());
            }
            sendLine(header.toString());
            mOut.write(payload);
            mOut.flush();

            position += want;
            frames++;
            if (progress != null)
                progress.onProgress(position, size);
        }

        JSONObject done = new JSONObject();
        try {
            done.put("t", "done");
            done.put("id", id);
            done.put("size", size);
            done.put("sha256", sha256);
            done.put("frames", frames);
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
        sendLine(done.toString());

        while (true) {
            JSONObject frame = readObject();
            String type = frame.optString("t");
            if ("ok".equals(type))
                return frame.toString();
            if ("error".equals(type))
                throw new IOException("上传失败：" + frame);
        }
    }

    private void sendLine(String line) throws IOException
    {
        mOut.write((line + "\n").getBytes(StandardCharsets.UTF_8));
        mOut.flush();
    }

    private JSONObject readObject() throws IOException
    {
        String line = readLine();
        if (line == null)
            throw new IOException("连接已关闭");
        try {
            return new JSONObject(line);
        } catch (JSONException e) {
            throw new IOException("无法解析控制帧：" + line);
        }
    }

    private String readLine() throws IOException
    {
        ByteArrayOutputStream buffer = new ByteArrayOutputStream();
        int c;
        while ((c = mIn.read()) != -1) {
            if (c == '\n')
                break;
            buffer.write(c);
        }
        if (c == -1) {
            mClosedByPeer = true;
            if (buffer.size() == 0)
                return null;
        }
        return new String(buffer.toByteArray(), StandardCharsets.UTF_8);
    }

    /** 读取数据帧负载，必须读满 len 字节。 */
    private byte[] readFully(int len) throws IOException
    {
        byte[] data = new byte[len];
        int read = 0;
        while (read < len) {
            int n = mIn.read(data, read, len - read);
            if (n < 0) {
                mClosedByPeer = true;
                throw new IOException("连接已关闭（负载不完整）");
            }
            read += n;
        }
        return data;
    }

    private static void closeQuietly(InputStream in)
    {
        if (in == null)
            return;
        try {
            in.close();
        } catch (IOException ignored) {
        }
    }

    private static String newId()
    {
        return UUID.randomUUID().toString().substring(0, 8);
    }

    private static String crc32Hex(byte[] data)
    {
        CRC32 crc = new CRC32();
        crc.update(data, 0, data.length);
        return String.format(Locale.US, "%08x", crc.getValue());
    }

    private static String toHex(byte[] sum)
    {
        StringBuilder hex = new StringBuilder(sum.length * 2);
        for (byte b : sum)
            hex.append(String.format(Locale.US, "%02x", b));
        return hex.toString();
    }

    private static String sha256Hex(byte[] data) throws IOException
    {
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            byte[] sum = digest.digest(data);
            StringBuilder hex = new StringBuilder(sum.length * 2);
            for (byte b : sum)
                hex.append(String.format(Locale.US, "%02x", b));
            return hex.toString();
        } catch (Exception e) {
            throw new IOException("计算 SHA-256 失败：" + e.getMessage());
        }
    }

    /** 流式计算文件 SHA-256，避免大文件整体读入内存。 */
    private static String sha256Hex(File file) throws IOException
    {
        InputStream in = null;
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            in = new FileInputStream(file);
            byte[] buffer = new byte[64 * 1024];
            int n;
            while ((n = in.read(buffer)) != -1)
                digest.update(buffer, 0, n);
            byte[] sum = digest.digest();
            StringBuilder hex = new StringBuilder(sum.length * 2);
            for (byte b : sum)
                hex.append(String.format(Locale.US, "%02x", b));
            return hex.toString();
        } catch (Exception e) {
            throw new IOException("计算 SHA-256 失败：" + e.getMessage());
        } finally {
            closeQuietly(in);
        }
    }
}
