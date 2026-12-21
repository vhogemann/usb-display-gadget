/*
 * CtlClient.java — Asynchronous TCP `:5566` client for `dl165_ctl_srv`.
 *
 * Runs mode/orientation/resolution commands on a dedicated single-thread
 * executor and delivers parsed `OK <mode> <orient> <res>` replies back onto
 * the Android UI thread.
 */

package com.firehd10.dl165;

import android.os.Handler;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

final class CtlClient {

    static final class Response {
        final String mode;
        final String orient;
        final String res;
        final boolean hasOrient;
        final boolean hasRes;

        Response(String mode, String orient, String res, boolean hasOrient, boolean hasRes) {
            this.mode = mode;
            this.orient = orient;
            this.res = res;
            this.hasOrient = hasOrient;
            this.hasRes = hasRes;
        }
    }

    interface Callback {
        void onResponse(Response response);
    }

    private final String host;
    private final int port;
    private final Handler uiHandler;
    private final ExecutorService executor = Executors.newSingleThreadExecutor();

    CtlClient(String host, int port, Handler uiHandler) {
        this.host = host;
        this.port = port;
        this.uiHandler = uiHandler;
    }

    void send(final String cmd,
              final String fallbackMode,
              final String fallbackOrient,
              final String fallbackRes,
              final Callback callback) {
        executor.execute(() -> {
            String resultMode = fallbackMode;
            String resultOrient = fallbackOrient;
            String resultRes = fallbackRes;
            boolean gotOrient = false;
            boolean gotRes = false;

            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress(host, port), 1500);
                s.setSoTimeout(6000);
                OutputStream out = s.getOutputStream();
                out.write((cmd + "\n").getBytes(StandardCharsets.US_ASCII));
                out.flush();
                BufferedReader in = new BufferedReader(
                        new InputStreamReader(s.getInputStream(), StandardCharsets.US_ASCII));
                String line = in.readLine();
                if (line != null && (line.startsWith("OK ") || line.startsWith("ERR "))) {
                    String[] parts = line.trim().split("\\s+");
                    if (parts.length >= 2) {
                        resultMode = parts[1];
                    }
                    if (parts.length >= 3) {
                        resultOrient = parts[2];
                        gotOrient = true;
                    }
                    if (parts.length >= 4) {
                        resultRes = parts[3];
                        gotRes = true;
                    }
                }
            } catch (Exception e) {
                resultMode = "no-ctl";
            }

            final Response resp = new Response(resultMode, resultOrient, resultRes, gotOrient, gotRes);
            uiHandler.post(() -> callback.onResponse(resp));
        });
    }

    void shutdown() {
        executor.shutdownNow();
    }
}
