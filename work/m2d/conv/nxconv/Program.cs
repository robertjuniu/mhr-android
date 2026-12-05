using System;
using System.Globalization;
using System.Runtime.InteropServices;

static class NativeLib {
    [DllImport("nxconv_native", EntryPoint = "nx_zstd_decompress")]
    public static extern long ZstdDecompress(byte[] src, nuint srcLen, byte[] dst, nuint dstCap);

    [DllImport("nxconv_native", EntryPoint = "nx_zstd_decompress_head")]
    public static extern int ZstdDecompressHead(byte[] src, nuint srcLen, byte[] dst, nuint headLen);

    [DllImport("nxconv_native", EntryPoint = "nx_crc32")]
    public static extern uint Crc32(byte[] data, nuint len);

    [DllImport("nxconv_native", EntryPoint = "nx_sha256")]
    static extern void Sha256Raw(byte[] data, nuint len, byte[] out32);

    [DllImport("nxconv_native", EntryPoint = "nx_aes128_ctr_xor")]
    public static extern void Aes128CtrXor(byte[] key16, ulong upperIv, ulong ctrOff, ref byte buf, nuint len);

    public static byte[] Sha256(byte[] data) {
        byte[] o = new byte[32];
        Sha256Raw(data, (nuint)data.Length, o);
        return o;
    }
}

static class Progress {
    static readonly object LockObj = new();

    public static void Emit(string stage, int permille, long done, long total, long rateBps, string label) {
        if (permille < 0) permille = 0;
        if (permille > 1000) permille = 1000;
        string clean = (label ?? "").Replace('\n', ' ').Replace('\r', ' ').Replace('\t', ' ');
        lock (LockObj) {
            Console.WriteLine($"PROG\t{stage}\t{permille}\t{done}\t{total}\t{rateBps}\t{clean}");
            Console.Out.Flush();
        }
    }

    public static void Event(string kind, string detail = "") {
        lock (LockObj) {
            Console.WriteLine($"EVENT\t{kind}\t{detail}");
            Console.Out.Flush();
        }
    }

    public static void Error(string msg) {
        lock (LockObj) {
            Console.Error.WriteLine($"[RED] {msg}");
            Console.Error.Flush();
        }
    }
}

static class Program {
    static int Main(string[] args) {
        CultureInfo.DefaultThreadCurrentCulture = CultureInfo.InvariantCulture;
        CultureInfo.DefaultThreadCurrentUICulture = CultureInfo.InvariantCulture;
        if (args.Length < 1) {
            Console.Error.WriteLine("usage: nxconv <inspect|extract|shaders> [args...]");
            return 2;
        }
        try {
            return args[0] switch {
                "inspect" => ExtractCmd.Inspect(args[1..]),
                "extract" => ExtractCmd.Extract(args[1..]),
                "shaders" => ShaderCmd.Run(args[1..]),
                _ => UsageError(args[0])
            };
        } catch (Exception ex) {
            Progress.Error($"{ex.GetType().Name}: {ex.Message}");
            return 4;
        }
    }

    static int UsageError(string cmd) {
        Progress.Error($"unknown command: {cmd}");
        return 2;
    }
}
