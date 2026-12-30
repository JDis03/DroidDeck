package com.droiddeck.launcher.core;

import android.util.Log;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.Proxy;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.Properties;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

public final class Downloader {
    private static final String TAG = "Downloader";
    private static final int CONNECT_TIMEOUT_MS = 10_000;
    private static final int STALL_TIMEOUT_MS = 15_000;
    private static final int HTTP_RANGE_NOT_SATISFIABLE = 416;
    private static final java.util.concurrent.ExecutorService CANCEL_EXECUTOR =
            java.util.concurrent.Executors.newCachedThreadPool(r -> {
                Thread thread = new Thread(r, "download-cancel");
                thread.setDaemon(true);
                return thread;
            });

    private static final ThreadLocal<java.util.LinkedHashMap<String, String>> FAILURES = ThreadLocal.withInitial(java.util.LinkedHashMap::new);

    private Downloader() {}

    /** One try on one source, as the runtime installer's diagnostics report it. */
    public static final class Attempt {
        public final String original;
        public final String source;
        public int httpStatus = -1;
        public String error;
        public long bytes;
        public long total = -1;
        public String outcome = "";

        public Attempt(String original, String source) {
            this.original = original;
            this.source = source;
        }
    }

    public interface AttemptSink { void onAttempt(Attempt attempt); }

    /** Set by a caller that wants one line per try (the runtime installer); null otherwise. */
    public static volatile AttemptSink attemptSink;

    /** The last try's line on this thread (downloads run on their caller's thread): an installer adds it to its message. */
    private static final ThreadLocal<String> LAST_ATTEMPT = new ThreadLocal<>();

    public static String lastAttemptSummary() { return LAST_ATTEMPT.get(); }

    private static String hostOf(String url) {
        try {
            String h = new java.net.URI(url).getHost();
            return h != null ? h : "unknown host";
        } catch (Exception e) {
            return "unreadable url";
        }
    }

    /**
     * One line for a download try, scrubbed: the host only (never the path, query or user info: signed URLs carry tokens),
     * the HTTP status or the exception (URLs inside its message cut to their host), bytes got of expected and the outcome.
     * A player log: the desktop package failed twice with only "download failed"; these lines existed only
     * while the Linux runtime installed (RuntimeInstallLog's sink).
     */
    public static String attemptLine(Attempt a) {
        String route = a.source != null && a.source.equals(a.original) ? "direct" : "mirror of " + hostOf(a.original);
        String err = a.error;
        if (err != null) {
            java.util.regex.Matcher m = java.util.regex.Pattern.compile("[a-zA-Z][a-zA-Z0-9+.-]*://[^\\s\"']+").matcher(err);
            StringBuffer sb = new StringBuffer();
            while (m.find()) m.appendReplacement(sb, java.util.regex.Matcher.quoteReplacement("<" + hostOf(m.group()) + ">"));
            m.appendTail(sb);
            err = sb.toString();
            if (err.length() > 160) err = err.substring(0, 160);
        }
        return "download " + (a.outcome == null || a.outcome.isEmpty() ? "try" : a.outcome) + ": host " + hostOf(a.source) + " (" + route + "), "
            + "HTTP " + (a.httpStatus < 0 ? "none" : String.valueOf(a.httpStatus)) + ", error " + (err == null ? "none" : err)
            + ", received " + a.bytes + " of " + (a.total < 0 ? "unknown" : String.valueOf(a.total)) + " bytes";
    }

    private static void report(Attempt a, Outcome outcome) {
        a.outcome = outcome.name();
        String line = attemptLine(a);
        LAST_ATTEMPT.set(line);
        Log.i(TAG, line);
        AttemptSink sink = attemptSink;
        if (sink == null) return;
        try {
            sink.onAttempt(a);
        } catch (RuntimeException e) {
            Log.w(TAG, "attempt sink", e);
        }
    }

    /**
     * How often and how patiently a request is repeated: a failed try (a timeout, a cut-off body, 408, 425,
     * 429 or 5xx) is made again after a backoff, round by round over the sources; other answers end that
     * source. From mainland China the component catalogs on raw.githubusercontent.com failed 2 times out of
     * 3, and one try stopped the first launch at the runtime catalog. Tests swap in a fast one.
     */
    public static final class Policy {
        final int rounds;
        final int maxTries;
        final long baseDelayMs;
        final long maxDelayMs;

        public Policy(int rounds, int maxTries, long baseDelayMs, long maxDelayMs) {
            this.rounds = Math.max(1, rounds);
            this.maxTries = Math.max(1, maxTries);
            this.baseDelayMs = Math.max(0, baseDelayMs);
            this.maxDelayMs = Math.max(this.baseDelayMs, maxDelayMs);
        }
    }

    /** Up to 4 rounds over the sources (at most 9 tries), waiting about 1, 2, then 4 s between rounds. */
    public static final Policy DEFAULT_POLICY = new Policy(4, 9, 1_000, 8_000);
    /** One try per source, as before the retries. */
    public static final Policy SINGLE_TRY = new Policy(1, Integer.MAX_VALUE, 0, 0);

    interface Sleeper { void sleep(long ms) throws InterruptedException; }

    static volatile Policy policy = DEFAULT_POLICY;
    static volatile Sleeper sleeper = Thread::sleep;
    private static final java.util.Random RANDOM = new java.util.Random();

    /** 408, 425, 429 and 5xx may pass; any other answer stays the same on that source. */
    static boolean retryable(int code) {
        return code == 408 || code == 425 || code == 429 || code >= 500;
    }

    /** Full-jitter backoff before round {@code round} (1-based): a random wait in [d/2, d], d = base * 2^(round-1), capped. */
    static long backoffMs(Policy p, int round, java.util.Random random) {
        if (round <= 0 || p.baseDelayMs == 0) return 0;
        long d = p.baseDelayMs << Math.min(round - 1, 20);
        if (d <= 0 || d > p.maxDelayMs) d = p.maxDelayMs;
        long half = d / 2;
        return half + (long) (random.nextDouble() * (d - half + 1));
    }

    /** Waits {@code ms} in short steps; false when the download was cancelled or the thread interrupted meanwhile. */
    private static boolean pause(long ms, java.util.function.BooleanSupplier cancelled) {
        try {
            for (long left = ms; ; ) {
                if (isCancelled(cancelled)) return false;
                if (left <= 0) return true;
                long step = Math.min(left, 100);
                sleeper.sleep(step);
                left -= step;
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /** Before round {@code round} (0-based): false when nothing is left to try or the wait was cut short. */
    private static boolean nextRound(Policy p, int round, boolean[] done, int tries, java.util.function.BooleanSupplier cancelled) {
        if (round == 0) return true;
        boolean left = false;
        for (boolean d : done) left |= !d;
        if (!left || tries >= p.maxTries) return false;
        return pause(backoffMs(p, round, RANDOM), cancelled);
    }

    /**
     * Upstream's (#2591/#2889) short reason per failed source for an installer's message ("host: HTTP 403; host: ..."), next to
     * ours' per-try lines above. Ours repeats a failed try round by round (Policy): a source is listed once, with the reason of
     * its first failure, so the list stays one entry per source in order.
     */
    public static String lastFailure() {
        java.util.LinkedHashMap<String, String> failures = FAILURES.get();
        return failures.isEmpty() ? null : String.join("; ", failures.values());
    }

    private static void failed(String url, String reason) {
        String host;
        try { host = new java.net.URI(url).getHost(); } catch (java.net.URISyntaxException e) { host = null; }
        FAILURES.get().putIfAbsent(url, (host == null ? url : host) + ": " + reason);
    }

    private static String describe(Exception e) {
        return e.getMessage() == null ? e.getClass().getSimpleName() : e.getClass().getSimpleName() + ": " + e.getMessage();
    }

    public static final class Cancellation implements java.util.function.BooleanSupplier {
        private final AtomicBoolean cancelled = new AtomicBoolean();
        private final AtomicReference<HttpURLConnection> connection = new AtomicReference<>();
        private final AtomicReference<InputStream> input = new AtomicReference<>();
        private final java.util.function.BooleanSupplier external;

        public Cancellation() { this(null); }
        public Cancellation(java.util.function.BooleanSupplier external) { this.external = external; }

        /*
         * a player log: closing the body stream here, while the download thread was still reading it, made Android's okhttp throw
         * IllegalStateException ("Unbalanced enter/exit" in AsyncTimeout.enter) on the download-cancel thread; only IOException
         * was caught, so it killed the app. With a connection attached, disconnect() is the documented abort and the stream is
         * left to the thread that reads it; the stream is closed from here only when there is no connection. Whatever either
         * throws stays on the cancel thread and is logged.
         */
        public void cancel() {
            cancelled.set(true);
            HttpURLConnection active = connection.get();
            if (active != null) disconnectAsync(active);
            InputStream activeInput = input.get();
            if (activeInput != null && active == null) closeAsync(activeInput);
        }

        private static void disconnectAsync(HttpURLConnection active) {
            CANCEL_EXECUTOR.execute(() -> {
                try { active.disconnect(); } catch (RuntimeException e) { Log.w(TAG, "cancel: disconnect threw " + e); }
            });
        }

        private static void closeAsync(InputStream active) {
            CANCEL_EXECUTOR.execute(() -> {
                try { active.close(); } catch (IOException | RuntimeException e) { Log.w(TAG, "cancel: closing the download threw " + e); }
            });
        }

        @Override public boolean getAsBoolean() {
            return cancelled.get() || (external != null && external.getAsBoolean());
        }

        void attach(HttpURLConnection active) {
            connection.set(active);
            if (getAsBoolean()) disconnectAsync(active);
        }

        void detach(HttpURLConnection active) { connection.compareAndSet(active, null); }

        void attach(InputStream active) {
            input.set(active);
            if (getAsBoolean() && connection.get() == null) closeAsync(active);
        }

        void detach(InputStream active) { input.compareAndSet(active, null); }
    }

    public static String downloadString(String url) {
        return downloadString(url, null);
    }

    public static String downloadString(String url, java.util.function.BooleanSupplier cancelled) {
        List<String> sources = DownloadSource.INSTANCE.candidates(url);
        FAILURES.remove();
        Policy p = policy;
        boolean[] done = new boolean[sources.size()];
        int tries = 0;
        for (int round = 0; round < p.rounds && nextRound(p, round, done, tries, cancelled); round++) {
            for (int i = 0; i < sources.size(); i++) {
                if (done[i]) continue;
                if (tries >= p.maxTries) break;
                if (isCancelled(cancelled)) return null;
                if (i > 0 || round > 0) Log.i(TAG, "retrying " + url + " via " + sources.get(i) + " (try " + (tries + 1) + ")");
                tries++;
                Fetch fetch = fetch(sources.get(i), cancelled);
                // A cancelled fetch says nothing about the source, so it must not count as a failure.
                if (isCancelled(cancelled)) return null;
                if (fetch.body != null) {
                    FAILURES.remove();
                    DownloadSource.INSTANCE.succeeded(sources.get(i));
                    return fetch.body;
                }
                if (fetch.fatal && sources.get(i).equals(url) && !onlyBackup(sources, done)) return null;
                if (!fetch.retry) done[i] = true;
            }
        }
        if (isCancelled(cancelled)) return null;
        Log.w(TAG, "gave up on " + url + " after " + tries + " tries");
        DownloadSource.INSTANCE.failed();
        return null;
    }

    /** GitHub says the file is not there, so its mirrors have nothing either: leaves only the backup; false when there is none. */
    private static boolean onlyBackup(List<String> sources, boolean[] done) {
        boolean left = false;
        for (int i = 0; i < sources.size(); i++) {
            if (!DownloadSource.INSTANCE.isBackup(sources.get(i))) done[i] = true;
            else left |= !done[i];
        }
        return left;
    }

    public static Boolean gone(String url) {
        Fetch fetch = fetch(url);
        if (fetch.body != null) return Boolean.FALSE;
        return fetch.fatal ? Boolean.TRUE : null;
    }

    public static String downloadDirect(String url) {
        FAILURES.remove();
        for (String source : DownloadSource.INSTANCE.withBackup(url)) {
            String body = fetch(source).body;
            if (body != null) return body;
        }
        return null;
    }

    public static boolean downloadFile(String url, File destination, boolean resume,
                                       java.util.function.Consumer<Float> progress) {
        return downloadFile(url, destination, resume, null, progress);
    }

    public static boolean downloadFile(String url, File destination, boolean resume, String expectedSha256,
                                       java.util.function.Consumer<Float> progress) {
        return downloadFile(url, destination, resume, expectedSha256, null, progress);
    }

    public static boolean downloadFile(String url, File destination, boolean resume, String expectedSha256,
                                       java.util.function.BooleanSupplier cancelled,
                                       java.util.function.Consumer<Float> progress) {
        if (expectedSha256 != null && !expectedSha256.matches("(?i)[0-9a-f]{64}"))
            throw new IllegalArgumentException("Expected SHA-256 must be 64 hex characters");
        return downloadCandidates(url, sources(url, expectedSha256), destination, resume, expectedSha256, cancelled, progress);
    }

    static List<String> sources(String url, String expectedSha256) {
        return expectedSha256 == null ? DownloadSource.INSTANCE.withBackup(url) : DownloadSource.INSTANCE.candidates(url);
    }

    static boolean downloadCandidates(String original, List<String> sources, File destination, boolean resume,
                                      String expectedSha256, java.util.function.Consumer<Float> progress) {
        return downloadCandidates(original, sources, destination, resume, expectedSha256, null, progress);
    }

    static boolean downloadCandidates(String original, List<String> sources, File destination, boolean resume,
                                      String expectedSha256, java.util.function.BooleanSupplier cancelled,
                                      java.util.function.Consumer<Float> progress) {
        Identity identity = loadIdentity(destination, resume, expectedSha256);
        FAILURES.remove();
        Policy p = policy;
        boolean[] done = new boolean[sources.size()];
        int tries = 0;
        for (int round = 0; round < p.rounds && nextRound(p, round, done, tries, cancelled); round++) {
            for (int i = 0; i < sources.size(); i++) {
                if (done[i]) continue;
                if (tries >= p.maxTries) break;
                String source = sources.get(i);
                if (isCancelled(cancelled)) return false;
                if (i > 0 || round > 0) Log.i(TAG, "retrying " + original + " via " + source + " (try " + (tries + 1) + ")");
                tries++;
                // A later round continues a cut-off file from the same source (attempt checks the validator).
                Attempt info = new Attempt(original, source);
                Outcome outcome = attempt(source, destination, resume || round > 0, identity, expectedSha256, cancelled, progress, info);
                report(info, outcome);
                // A cancel is not a source failure: no other mirror, and no DownloadSource.failed().
                if (outcome == Outcome.CANCELLED) return false;
                if (outcome == Outcome.DONE) {
                    if (expectedSha256 != null) {
                        String actualSha256 = Hashes.sha256(destination);
                        if (isCancelled(cancelled)) return false;
                        if (!expectedSha256.equalsIgnoreCase(actualSha256)) {
                            Log.w(TAG, "checksum mismatch from " + source + "; trying another source");
                            info.error = "checksum mismatch (got " + actualSha256 + ")";
                            failed(source, "checksum mismatch");
                            report(info, Outcome.REFUSED);
                            if (!discardPartial(destination, identity)) return false;
                            done[i] = true;
                            continue;
                        }
                    }
                    if (isCancelled(cancelled)) return false;
                    resumeFile(destination).delete();
                    FAILURES.remove();
                    DownloadSource.INSTANCE.succeeded(source);
                    if (progress != null) progress.accept(1f);
                    return true;
                }
                if (outcome == Outcome.FATAL && source.equals(original) && !onlyBackup(sources, done)) return false;
                if (outcome != Outcome.RETRY) done[i] = true;
            }
        }
        if (isCancelled(cancelled)) return false;
        Log.w(TAG, "gave up on " + original + " after " + tries + " tries");
        DownloadSource.INSTANCE.failed();
        return false;
    }

    /** RETRY may pass on another try; REFUSED (an HTTP answer that stays the same, like 403) and FATAL end that source. */
    private enum Outcome { DONE, RETRY, REFUSED, FATAL, CANCELLED }

    private static boolean isCancelled(java.util.function.BooleanSupplier cancelled) {
        return cancelled != null && cancelled.getAsBoolean();
    }

    private static final class Identity {
        private String source;
        private String etag;
    }

    private static File resumeFile(File dest) {
        return new File(dest.getPath() + ".resume.properties");
    }

    private static boolean strongETag(String value) {
        return value != null && !value.isEmpty() && !value.startsWith("W/");
    }

    private static Identity loadIdentity(File dest, boolean resume, String expectedSha256) {
        Identity identity = new Identity();
        File marker = resumeFile(dest);
        if (!resume || !dest.isFile() || dest.length() == 0) {
            marker.delete();
            return identity;
        }
        try (FileInputStream in = new FileInputStream(marker)) {
            Properties p = new Properties();
            p.load(in);
            String source = p.getProperty("source");
            String etag = p.getProperty("etag");
            String expected = p.getProperty("sha256", "");
            if (source != null && source.startsWith("http") && strongETag(etag)
                    && expected.equals(expectedSha256 == null ? "" : expectedSha256.toLowerCase(java.util.Locale.ROOT))) {
                identity.source = source;
                identity.etag = etag;
                return identity;
            }
        } catch (IOException e) {
        }
        if (!discardPartial(dest, identity)) Log.w(TAG, "could not discard unidentified partial " + dest);
        return identity;
    }

    private static boolean discardPartial(File dest, Identity identity) {
        identity.source = null;
        identity.etag = null;
        File marker = resumeFile(dest);
        return (!dest.exists() || dest.delete()) && (!marker.exists() || marker.delete());
    }

    private static void saveIdentity(File dest, Identity identity, String expectedSha256) {
        File marker = resumeFile(dest);
        if (!strongETag(identity.etag)) {
            marker.delete();
            return;
        }
        Properties p = new Properties();
        p.setProperty("source", identity.source);
        p.setProperty("etag", identity.etag);
        p.setProperty("sha256", expectedSha256 == null ? "" : expectedSha256.toLowerCase(java.util.Locale.ROOT));
        try (FileOutputStream out = new FileOutputStream(marker)) {
            p.store(out, "DroidDeck partial download validator");
        } catch (IOException e) {
            marker.delete();
            Log.w(TAG, "cannot persist download validator", e);
        }
    }

    private static Outcome attempt(String url, File destination, boolean resume, Identity identity,
                                   String expectedSha256, java.util.function.BooleanSupplier cancelled,
                                   java.util.function.Consumer<Float> progress, Attempt info) {
        if (isCancelled(cancelled)) return Outcome.CANCELLED;
        HttpURLConnection connection = null;
        long have = resume && destination.isFile() ? destination.length() : 0;
        try {
            if (have > 0 && (!url.equals(identity.source) || !strongETag(identity.etag))) {
                // A new source or unvalidated bytes must restart from byte zero.
                if (!discardPartial(destination, identity)) return Outcome.REFUSED;
                have = 0;
            }
            connection = open(url, STALL_TIMEOUT_MS);
            if (cancelled instanceof Cancellation) ((Cancellation) cancelled).attach(connection);
            if (have > 0) {
                connection.setRequestProperty("Range", "bytes=" + have + "-");
                connection.setRequestProperty("If-Range", identity.etag);
            }
            int code = connection.getResponseCode();
            info.httpStatus = code;
            if (have > 0 && code == HTTP_RANGE_NOT_SATISFIABLE) {
                connection.disconnect();
                if (!discardPartial(destination, identity)) return Outcome.REFUSED;
                return attempt(url, destination, false, identity, expectedSha256, cancelled, progress, info);
            }
            if (code / 100 != 2) {
                Log.w(TAG, url + " -> HTTP " + code);
                failed(url, "HTTP " + code);
                return code == HttpURLConnection.HTTP_NOT_FOUND || code == HttpURLConnection.HTTP_GONE
                        ? Outcome.FATAL : retryable(code) ? Outcome.RETRY : Outcome.REFUSED;
            }
            boolean appending = code == HttpURLConnection.HTTP_PARTIAL;
            if (appending && !rangeStartsAt(connection.getHeaderField("Content-Range"), have)) {
                connection.disconnect();
                if (!discardPartial(destination, identity)) return Outcome.REFUSED;
                return attempt(url, destination, false, identity, expectedSha256, cancelled, progress, info);
            }
            String etag = connection.getHeaderField("ETag");
            if (have > 0 && appending && (!strongETag(etag) || !etag.equals(identity.etag))) {
                connection.disconnect();
                if (!discardPartial(destination, identity)) return Outcome.REFUSED;
                return attempt(url, destination, false, identity, expectedSha256, cancelled, progress, info);
            }
            if (!appending && have > 0) {
                // If-Range may legitimately return full 200 when representation changed.
                if (!discardPartial(destination, identity)) return Outcome.REFUSED;
                have = 0;
            }
            if (!appending) have = 0;
            long length = connection.getContentLengthLong();
            long total = appending ? rangeTotal(connection.getHeaderField("Content-Range")) : -1;
            if (total < 0) total = length < 0 ? -1 : length + have;
            info.total = total;
            File parent = destination.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            identity.source = url;
            identity.etag = strongETag(etag) ? etag : null;
            saveIdentity(destination, identity, expectedSha256);
            long written = have;
            InputStream input = connection.getInputStream();
            if (cancelled instanceof Cancellation) ((Cancellation) cancelled).attach(input);
            try (InputStream in = new BufferedInputStream(input, 1 << 16);
                 OutputStream out = new FileOutputStream(destination, appending)) {
                byte[] buffer = new byte[1 << 16];
                long lastReport = 0;
                for (int read = in.read(buffer); read > 0; read = in.read(buffer)) {
                    out.write(buffer, 0, read);
                    written += read;
                    info.bytes = written;
                    if (isCancelled(cancelled)) return Outcome.CANCELLED;
                    if (progress != null && written - lastReport > (1 << 20)) {
                        lastReport = written;
                        progress.accept(total > 0 ? written / (float) total : -1f);
                    }
                }
            } finally {
                if (cancelled instanceof Cancellation) ((Cancellation) cancelled).detach(input);
            }
            if (isCancelled(cancelled)) return Outcome.CANCELLED;
            if (total > 0 && written < total) {
                info.error = "body ended early";
                failed(url, "connection closed after " + written + " of " + total + " bytes");
                return Outcome.RETRY;
            }
            return Outcome.DONE;
        } catch (Exception e) {
            if (isCancelled(cancelled)) return Outcome.CANCELLED;
            Log.w(TAG, "download " + url, e);
            info.error = e.getClass().getSimpleName() + ": " + e.getMessage();
            failed(url, describe(e));
            return Outcome.RETRY;
        } finally {
            if (connection != null) {
                if (cancelled instanceof Cancellation) ((Cancellation) cancelled).detach(connection);
                connection.disconnect();
            }
        }
    }

    static boolean rangeStartsAt(String contentRange, long start) {
        if (contentRange == null) return false;
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("^\\s*bytes\\s+(\\d+)-\\d+/(?:\\d+|\\*)\\s*$").matcher(contentRange);
        return m.matches() && Long.parseLong(m.group(1)) == start;
    }

    static long rangeTotal(String contentRange) {
        if (contentRange == null) return -1;
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("^\\s*bytes\\s+\\d+-\\d+/(\\d+)\\s*$").matcher(contentRange);
        return m.matches() ? Long.parseLong(m.group(1)) : -1;
    }

    private static final class Fetch {
        final String body;
        final boolean fatal;
        /** Another try may answer differently (no answer, or 408/425/429/5xx). */
        final boolean retry;

        Fetch(String body, boolean fatal) {
            this(body, fatal, !fatal);
        }

        Fetch(String body, boolean fatal, boolean retry) {
            this.body = body;
            this.fatal = fatal;
            this.retry = retry;
        }
    }

    private static Fetch fetch(String url) {
        return fetch(url, null);
    }

    private static Fetch fetch(String url, java.util.function.BooleanSupplier cancelled) {
        HttpURLConnection connection = null;
        Cancellation token = cancelled instanceof Cancellation ? (Cancellation) cancelled : null;
        try {
            connection = open(url, STALL_TIMEOUT_MS);
            if (token != null) token.attach(connection);
            int code = connection.getResponseCode();
            if (code / 100 != 2) {
                Log.w(TAG, url + " -> HTTP " + code);
                failed(url, "HTTP " + code);
                return new Fetch(null, code == HttpURLConnection.HTTP_NOT_FOUND || code == HttpURLConnection.HTTP_GONE, retryable(code));
            }
            try (InputStream in = connection.getInputStream();
                 ByteArrayOutputStream out = new ByteArrayOutputStream()) {
                FileUtils.copy(in, out);
                return new Fetch(new String(out.toByteArray(), StandardCharsets.UTF_8), false);
            }
        } catch (Exception e) {
            if (isCancelled(cancelled)) return new Fetch(null, false);
            Log.w(TAG, "GET " + url, e);
            failed(url, describe(e));
            return new Fetch(null, false);
        } finally {
            if (connection != null) {
                if (token != null) token.detach(connection);
                connection.disconnect();
            }
        }
    }

    /** Tests only: sends every request to a local server (CatalogPinGoldenTest's fake upstream). null in the app. */
    static volatile java.util.function.UnaryOperator<String> testRedirect;

    private static HttpURLConnection open(String url, int readTimeoutMs) throws java.io.IOException {
        java.util.function.UnaryOperator<String> redirect = testRedirect;
        if (redirect != null) url = redirect.apply(url);
        // An explicit Proxy routes the connection through the app setting instead of the system-wide proxy.
        Proxy proxy = DownloadSource.INSTANCE.httpProxy();
        HttpURLConnection connection = (HttpURLConnection) (proxy != null
                ? new URL(url).openConnection(proxy) : new URL(url).openConnection());
        connection.setConnectTimeout(CONNECT_TIMEOUT_MS);
        connection.setReadTimeout(readTimeoutMs);
        connection.setInstanceFollowRedirects(true);
        connection.setRequestProperty("User-Agent", "DroidDeck-Android");
        return connection;
    }
}
