import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.zip.*;

public class PackApk {
    private static final int BUF_SIZE = 1024 * 1024;

    static void addBytes(ZipOutputStream zos, String name, byte[] data, boolean store) throws IOException {
        ZipEntry ze = new ZipEntry(name);
        if (store) {
            ze.setMethod(ZipEntry.STORED);
            ze.setSize(data.length);
            ze.setCompressedSize(data.length);
            CRC32 crc = new CRC32();
            crc.update(data);
            ze.setCrc(crc.getValue());
        } else {
            ze.setMethod(ZipEntry.DEFLATED);
        }
        zos.putNextEntry(ze);
        zos.write(data);
        zos.closeEntry();
    }

    static long computeCrc32(Path file, byte[] buf) throws IOException {
        CRC32 crc = new CRC32();
        try (InputStream in = new BufferedInputStream(Files.newInputStream(file), BUF_SIZE)) {
            int n;
            while ((n = in.read(buf)) > 0) {
                crc.update(buf, 0, n);
            }
        }
        return crc.getValue();
    }

    static void addFileStreaming(ZipOutputStream zos, String name, Path file, boolean store, byte[] buf) throws IOException {
        long size = Files.size(file);
        ZipEntry ze = new ZipEntry(name);
        if (store) {
            ze.setMethod(ZipEntry.STORED);
            ze.setSize(size);
            ze.setCompressedSize(size);
            ze.setCrc(computeCrc32(file, buf));
        } else {
            ze.setMethod(ZipEntry.DEFLATED);
        }
        zos.putNextEntry(ze);
        try (InputStream in = new BufferedInputStream(Files.newInputStream(file), BUF_SIZE)) {
            int n;
            while ((n = in.read(buf)) > 0) {
                zos.write(buf, 0, n);
            }
        }
        zos.closeEntry();
    }

    static void collectDir(Path gameRoot, Path subDir, List<Path> out) throws IOException {
        if (!Files.isDirectory(subDir)) return;
        try (var stream = Files.walk(subDir)) {
            stream.filter(Files::isRegularFile)
                  .sorted()
                  .forEach(out::add);
        }
    }

    static boolean shouldStoreUncompressed(String relPath) {
        String low = relPath.toLowerCase(Locale.ROOT);
        // .pop cutscenes are already compressed MPEG/video streams; storing saves pack & extract CPU time
        return low.endsWith(".pop");
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 5) {
            System.err.println("Usage: PackApk base.apk out.apk classes.dex libSDL2.so libmain.so [gameDataDir]");
            System.exit(1);
        }
        Path baseApk = Paths.get(args[0]);
        Path outApk  = Paths.get(args[1]);
        Path dexFile = Paths.get(args[2]);
        Path sdlSo   = Paths.get(args[3]);
        Path mainSo  = Paths.get(args[4]);
        Path gameDir = (args.length >= 6 && !args[5].isEmpty()) ? Paths.get(args[5]) : null;

        byte[] buf = new byte[BUF_SIZE];

        try (ZipFile zin = new ZipFile(baseApk.toFile());
             ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(outApk), 2 * BUF_SIZE))) {
            // Fast DEFLATE level 1 keeps full-APK build time brisk while shrinking DATA.PCK to ~32%
            zos.setLevel(gameDir != null ? Deflater.BEST_SPEED : Deflater.DEFAULT_COMPRESSION);

            Enumeration<? extends ZipEntry> en = zin.entries();
            while (en.hasMoreElements()) {
                ZipEntry src = en.nextElement();
                byte[] data = zin.getInputStream(src).readAllBytes();
                boolean store = (src.getMethod() == ZipEntry.STORED);
                addBytes(zos, src.getName(), data, store);
            }
            addFileStreaming(zos, "classes.dex", dexFile, false, buf);
            addFileStreaming(zos, "lib/arm64-v8a/libSDL2.so", sdlSo, false, buf);
            addFileStreaming(zos, "lib/arm64-v8a/libmain.so", mainSo, false, buf);

            if (gameDir != null) {
                List<Path> gameFiles = new ArrayList<>();
                for (String topFile : new String[] { "comm2.exe", "DATA.PCK", "DATA2.PCK" }) {
                    Path p = gameDir.resolve(topFile);
                    if (!Files.isRegularFile(p)) {
                        throw new FileNotFoundException("Missing required game file: " + p);
                    }
                    gameFiles.add(p);
                }
                collectDir(gameDir, gameDir.resolve("DATA"), gameFiles);
                collectDir(gameDir, gameDir.resolve("OUTPUT"), gameFiles);

                StringBuilder manifest = new StringBuilder();
                long totalRaw = 0;
                int idx = 0;
                for (Path f : gameFiles) {
                    idx++;
                    String rel = gameDir.relativize(f).toString().replace('\\', '/');
                    long sz = Files.size(f);
                    totalRaw += sz;
                    manifest.append(rel).append('|').append(sz).append('\n');
                    boolean store = shouldStoreUncompressed(rel);
                    System.out.printf("  [%2d/%2d] Packing %-38s (%6.1f MB, %s)%n",
                            idx, gameFiles.size(), rel, sz / (1024.0 * 1024.0), store ? "STORE" : "DEFLATE");
                    addFileStreaming(zos, "assets/comm2/" + rel, f, store, buf);
                }
                addBytes(zos, "assets/comm2/manifest.txt",
                        manifest.toString().getBytes(StandardCharsets.UTF_8), false);
                System.out.printf("  Bundled %d game files (%.1f MB raw) into %s%n",
                        gameFiles.size(), totalRaw / (1024.0 * 1024.0), outApk.getFileName());
            }
        }
    }
}
