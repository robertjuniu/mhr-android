using System;
using System.Buffers.Binary;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Ryujinx.Common.Memory;
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using ZstdSharp;
using ZstdSharp.Unsafe;

static class ShaderCmd {
    const int SbAlign = 256;
    const int Subgroup = 128;
    const int GatherBias = 8;
    const int ZstdLevel = 3;
    const ulong RiseCullKey = 0xEEEB02284C2A5054UL;
    const string RiseCullOrigSha256 = "0418a3eb1604eeeda9f1ed5ad054aea798d8fb11e07976575caa7ecab363a085";

    static readonly string[] SdfStages = { "vs", "hs", "ds", "gs", "ps", "cs" };
    static readonly Dictionary<string, uint> StageNum = new() {
        ["vs"] = 0, ["ps"] = 1, ["gs"] = 2, ["hs"] = 3, ["ds"] = 4, ["cs"] = 5
    };

    // Usage:
    //   nxconv shaders <romfs_dir> <work_dir> <out_dmsv> [--jobs N] [--resume] [--limit N]
    //   nxconv shaders --vmap <vmap_path> <keys_path> <work_dir> <out_dmsv> [--jobs N] [--resume] [--limit N] -- <src1> [src2 ...]
    public static int Run(string[] args) {
        if (args.Length < 3) { Progress.Error("shaders <romfs_dir> <work_dir> <out_dmsv> [--jobs N] [--resume]"); return 2; }
        string romfsDir = null, vmapPath = null, keysPath = null, workDir, outDmsv;
        var vmapSources = new List<string>();
        int argIdx;
        if (args[0] == "--vmap") {
            if (args.Length < 5) { Progress.Error("shaders --vmap <vmap> <keys> <work_dir> <out_dmsv> -- <sources...>"); return 2; }
            vmapPath = args[1];
            keysPath = args[2];
            workDir = args[3];
            outDmsv = args[4];
            argIdx = 5;
        } else {
            romfsDir = args[0];
            workDir = args[1];
            outDmsv = args[2];
            argIdx = 3;
        }
        int jobs = Math.Max(1, Math.Min(6, Environment.ProcessorCount));
        bool resume = false;
        int limit = 0;
        bool afterDash = false;
        for (int i = argIdx; i < args.Length; i++) {
            if (!afterDash && args[i] == "--") { afterDash = true; continue; }
            if (afterDash) { vmapSources.Add(args[i]); continue; }
            if (args[i] == "--resume") resume = true;
            else if (args[i] == "--jobs" && i + 1 < args.Length) jobs = Math.Max(1, Math.Min(8, int.Parse(args[++i])));
            else if (args[i] == "--limit" && i + 1 < args.Length) limit = int.Parse(args[++i]);
        }
        if (vmapPath != null && vmapSources.Count == 0) {
            Progress.Error("shaders --vmap requires source files after --");
            return 2;
        }

        Directory.CreateDirectory(workDir);
        string indexPath = Path.Combine(workDir, "sdf_jobs.bin");
        string journalPath = Path.Combine(workDir, "shaders_done.journal");

        // Phase 3A: scan PAKs for SDF shaders (cached in sdf_jobs.bin for instant resume)
        List<ShaderJobRec> allJobs;
        if (resume && IsValidIndex(indexPath)) {
            Progress.Emit("shaders", 5, 0, 1, 0, "Carregando índice de shaders...");
            allJobs = LoadIndex(indexPath);
        } else {
            allJobs = ScanPaksAndSaveIndex(romfsDir, vmapPath, keysPath, vmapSources, indexPath);
        }
        if (limit > 0 && allJobs.Count > limit) allJobs = allJobs.GetRange(0, limit);
        int total = allJobs.Count;
        if (total == 0) { Progress.Error("Nenhum shader SDF encontrado nos arquivos .pak"); return 3; }

        // Load existing journal entries for resume
        var doneMap = new Dictionary<ulong, JournalEntry>();
        long validEnd = 0;
        if (resume && File.Exists(journalPath)) {
            validEnd = LoadJournal(journalPath, doneMap);
            using var tf = new FileStream(journalPath, FileMode.Open, FileAccess.Write, FileShare.Read);
            if (tf.Length != validEnd) tf.SetLength(validEnd);
        } else if (File.Exists(journalPath)) {
            File.Delete(journalPath);
        }

        var pending = new List<ShaderJobRec>(total);
        foreach (var j in allJobs) if (!doneMap.ContainsKey(j.OutKey)) pending.Add(j);

        int doneCount = doneMap.Count;
        int failedCount = 0;
        var sw = Stopwatch.StartNew();
        long lastEmitMs = -1000;
        int rateStartDone = doneCount;
        long rateStartMs = 0;
        long lastRate = 0;

        void EmitProg(string label, bool force = false) {
            long ms = sw.ElapsedMilliseconds;
            if (!force && ms - lastEmitMs < 250) return;
            long dt = ms - rateStartMs;
            if (dt >= 1000) {
                lastRate = (long)((doneCount - rateStartDone) * 1000.0 / dt);
                if (lastRate < 0) lastRate = 0;
                rateStartDone = doneCount;
                rateStartMs = ms;
            }
            int pm = 50 + (int)Math.Min(900, doneCount * 900L / Math.Max(1, total));
            Progress.Emit("shaders", pm, doneCount, total, lastRate, label);
            lastEmitMs = ms;
        }

        EmitProg($"{doneCount}/{total} shaders", force: true);

        // Phase 3B: parallel translation -> append-only journal with CRC32
        using (var jfs = new FileStream(journalPath, FileMode.OpenOrCreate, FileAccess.Write, FileShare.Read, 1 << 20)) {
            jfs.Seek(validEnd, SeekOrigin.Begin);
            object writeLock = new();
            int sinceFlush = 0;

            var opts = new ParallelOptions { MaxDegreeOfParallelism = jobs };
            Parallel.ForEach(
                Partitioner.Create(0, pending.Count, 8),
                opts,
                () => new ThreadLocalState(),
                (range, _, tls) => {
                    for (int idx = range.Item1; idx < range.Item2; idx++) {
                        var rec = pending[idx];
                        try {
                            var (spv, refl) = TranslateShader(rec);
                            byte[] stored = CompressSpv(tls.Compressor, spv, out uint rawSize);
                            byte[] packet = BuildJournalPacket(rec.OutKey, StageNum[rec.Stage], stored, rawSize, refl);
                            lock (writeLock) {
                                long pos = jfs.Position;
                                jfs.Write(packet, 0, packet.Length);
                                doneMap[rec.OutKey] = new JournalEntry {
                                    Key = rec.OutKey,
                                    Stage = StageNum[rec.Stage],
                                    DataOffset = pos + 28,
                                    SpvLen = (uint)stored.Length,
                                    SpvSize = rawSize,
                                    ReflLen = (uint)refl.Length
                                };
                                sinceFlush++;
                                if (sinceFlush >= 200) { jfs.Flush(); sinceFlush = 0; }
                                doneCount++;
                                EmitProg($"{doneCount}/{total} shaders");
                            }
                        } catch (Exception ex) {
                            Interlocked.Increment(ref failedCount);
                            Console.Error.WriteLine($"[WARN] shader {rec.OutKey:x16} ({rec.Stage}): {ex.Message.Split('\n')[0]}");
                        }
                    }
                    return tls;
                },
                tls => tls.Dispose()
            );
            jfs.Flush(flushToDisk: true);
        }

        // Phase 3C: pack final shaders.dmsv streaming directly from journal (low RAM!)
        Progress.Emit("shaders", 960, doneCount, total, lastRate, "Empacotando shaders.dmsv...");
        var sorted = doneMap.Values.OrderBy(e => e.Key).ToList();
        string tmpOut = outDmsv + ".tmp";
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(outDmsv)));
        using (var src = new FileStream(journalPath, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20))
        using (var dst = new FileStream(tmpOut, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20)) {
            uint count = (uint)sorted.Count;
            uint dataOff = 12u + 32u * count;
            // Header
            Span<byte> hdr = stackalloc byte[12];
            hdr[0] = (byte)'D'; hdr[1] = (byte)'M'; hdr[2] = (byte)'S'; hdr[3] = (byte)'V';
            BinaryPrimitives.WriteUInt32LittleEndian(hdr[4..8], 2u);
            BinaryPrimitives.WriteUInt32LittleEndian(hdr[8..12], count);
            dst.Write(hdr);
            // Table
            Span<byte> ent = stackalloc byte[32];
            uint cur = dataOff;
            foreach (var e in sorted) {
                BinaryPrimitives.WriteUInt64LittleEndian(ent[0..8], e.Key);
                BinaryPrimitives.WriteUInt32LittleEndian(ent[8..12], e.Stage);
                BinaryPrimitives.WriteUInt32LittleEndian(ent[12..16], cur);
                BinaryPrimitives.WriteUInt32LittleEndian(ent[16..20], e.SpvLen);
                BinaryPrimitives.WriteUInt32LittleEndian(ent[20..24], cur + e.SpvLen);
                BinaryPrimitives.WriteUInt32LittleEndian(ent[24..28], e.ReflLen);
                BinaryPrimitives.WriteUInt32LittleEndian(ent[28..32], e.SpvSize);
                dst.Write(ent);
                cur += e.SpvLen + e.ReflLen;
            }
            // Payload streaming
            byte[] copyBuf = new byte[1 << 20];
            for (int i = 0; i < sorted.Count; i++) {
                var e = sorted[i];
                int need = (int)(e.SpvLen + e.ReflLen);
                if (copyBuf.Length < need) copyBuf = new byte[need];
                src.Seek(e.DataOffset, SeekOrigin.Begin);
                src.ReadExactly(copyBuf, 0, need);
                dst.Write(copyBuf, 0, need);
                if ((i & 1023) == 0) {
                    int pm = 960 + (int)(i * 39L / Math.Max(1, sorted.Count));
                    Progress.Emit("shaders", pm, doneCount, total, lastRate, "Empacotando shaders.dmsv...");
                }
            }
            dst.Flush(flushToDisk: true);
        }
        if (File.Exists(outDmsv)) File.Delete(outDmsv);
        File.Move(tmpOut, outDmsv);

        // Clean up temporary index/journal on success
        try { File.Delete(journalPath); } catch { }
        try { File.Delete(indexPath); } catch { }

        Progress.Emit("shaders", 1000, doneCount, total, lastRate, $"Concluído: {sorted.Count} shaders ({failedCount} falhas)");
        Console.WriteLine($"DMSV_READY\t{outDmsv}\t{sorted.Count}\t{failedCount}");
        return 0;
    }

    sealed class ThreadLocalState : IDisposable {
        public readonly Compressor Compressor;
        public ThreadLocalState() {
            Compressor = new Compressor(ZstdLevel);
            Compressor.SetParameter(ZSTD_cParameter.ZSTD_c_checksumFlag, 1);
        }
        public void Dispose() => Compressor.Dispose();
    }

    static byte[] CompressSpv(Compressor comp, byte[] spv, out uint rawSize) {
        var compressed = comp.Wrap(spv);
        if (compressed.Length < spv.Length) {
            rawSize = (uint)spv.Length;
            return compressed.ToArray();
        }
        rawSize = 0;
        return spv;
    }

    // ---------------- Journal (append-only, CRC32 verified) ----------------
    struct JournalEntry {
        public ulong Key;
        public uint Stage, SpvLen, SpvSize, ReflLen;
        public long DataOffset;
    }

    static byte[] BuildJournalPacket(ulong key, uint stage, byte[] spv, uint spvSize, byte[] refl) {
        int payloadLen = spv.Length + refl.Length;
        byte[] pkt = new byte[28 + payloadLen + 4];
        pkt[0] = (byte)'S'; pkt[1] = (byte)'H'; pkt[2] = (byte)'J'; pkt[3] = (byte)'1';
        BinaryPrimitives.WriteUInt64LittleEndian(pkt.AsSpan(4, 8), key);
        BinaryPrimitives.WriteUInt32LittleEndian(pkt.AsSpan(12, 4), stage);
        BinaryPrimitives.WriteUInt32LittleEndian(pkt.AsSpan(16, 4), (uint)spv.Length);
        BinaryPrimitives.WriteUInt32LittleEndian(pkt.AsSpan(20, 4), spvSize);
        BinaryPrimitives.WriteUInt32LittleEndian(pkt.AsSpan(24, 4), (uint)refl.Length);
        Buffer.BlockCopy(spv, 0, pkt, 28, spv.Length);
        Buffer.BlockCopy(refl, 0, pkt, 28 + spv.Length, refl.Length);
        uint crc = NativeLib.Crc32(pkt, (nuint)(28 + payloadLen));
        BinaryPrimitives.WriteUInt32LittleEndian(pkt.AsSpan(28 + payloadLen, 4), crc);
        return pkt;
    }

    static long LoadJournal(string path, Dictionary<ulong, JournalEntry> map) {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20);
        byte[] hdr = new byte[28];
        byte[] buf = new byte[1 << 20];
        long validPos = 0;
        while (fs.Position + 32 <= fs.Length) {
            long start = fs.Position;
            if (fs.Read(hdr, 0, 28) != 28) break;
            if (hdr[0] != 'S' || hdr[1] != 'H' || hdr[2] != 'J' || hdr[3] != '1') break;
            ulong key = BinaryPrimitives.ReadUInt64LittleEndian(hdr.AsSpan(4, 8));
            uint stage = BinaryPrimitives.ReadUInt32LittleEndian(hdr.AsSpan(12, 4));
            uint spvLen = BinaryPrimitives.ReadUInt32LittleEndian(hdr.AsSpan(16, 4));
            uint spvSize = BinaryPrimitives.ReadUInt32LittleEndian(hdr.AsSpan(20, 4));
            uint reflLen = BinaryPrimitives.ReadUInt32LittleEndian(hdr.AsSpan(24, 4));
            long recTotal = 28L + spvLen + reflLen + 4L;
            if (spvLen > (64u << 20) || reflLen > (16u << 20) || start + recTotal > fs.Length) break;
            int bodyWithHdr = (int)(28 + spvLen + reflLen);
            if (buf.Length < bodyWithHdr + 4) buf = new byte[bodyWithHdr + 4];
            Buffer.BlockCopy(hdr, 0, buf, 0, 28);
            int rest = bodyWithHdr - 28 + 4;
            if (fs.Read(buf, 28, rest) != rest) break;
            uint storedCrc = BinaryPrimitives.ReadUInt32LittleEndian(buf.AsSpan(bodyWithHdr, 4));
            uint calcCrc = NativeLib.Crc32(buf, (nuint)bodyWithHdr);
            if (storedCrc != calcCrc) break;
            map[key] = new JournalEntry {
                Key = key, Stage = stage, DataOffset = start + 28,
                SpvLen = spvLen, SpvSize = spvSize, ReflLen = reflLen
            };
            validPos = start + recTotal;
        }
        return validPos;
    }

    // ---------------- Phase 3A: KPKA v4 + SDF\0 scanner ----------------
    sealed class ShaderJobRec {
        public ulong BaseKey, OutKey;
        public string Stage;
        public int GsInput; // -1 = default (Triangles), else 0,1,2,4
        public byte[] Ctl, Code;
    }

    struct PakEnt {
        public ulong Hash;
        public long Off, Csz, Usz, Attr;
    }

    static bool IsValidIndex(string path) {
        if (!File.Exists(path)) return false;
        long len = new FileInfo(path).Length;
        if (len < 12) return false;
        using var fs = File.OpenRead(path);
        byte[] m = new byte[4];
        fs.ReadExactly(m, 0, 4);
        if (m[0] != 'S' || m[1] != 'I' || m[2] != 'D' || m[3] != '1') return false;
        fs.Seek(len - 4, SeekOrigin.Begin);
        fs.ReadExactly(m, 0, 4);
        return m[0] == 'D' && m[1] == 'O' && m[2] == 'N' && m[3] == 'E';
    }

    static List<ShaderJobRec> LoadIndex(string path) {
        var list = new List<ShaderJobRec>();
        using var br = new BinaryReader(new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20));
        br.ReadBytes(4); // SID1
        int n = br.ReadInt32();
        list.Capacity = n;
        for (int i = 0; i < n; i++) {
            ulong bk = br.ReadUInt64();
            ulong ok = br.ReadUInt64();
            byte stIdx = br.ReadByte();
            sbyte gs = br.ReadSByte();
            int cl = br.ReadInt32();
            int dl = br.ReadInt32();
            byte[] ctl = br.ReadBytes(cl);
            byte[] code = br.ReadBytes(dl);
            list.Add(new ShaderJobRec { BaseKey = bk, OutKey = ok, Stage = SdfStages[stIdx], GsInput = gs, Ctl = ctl, Code = code });
        }
        return list;
    }

    static List<ShaderJobRec> ScanPaksAndSaveIndex(string romfsDir, string vmapPath, string keysPath, List<string> vmapSources, string indexPath) {
        using var vmap = vmapPath != null ? new VmapReader(vmapPath, keysPath, vmapSources) : null;
        var pakEntries = new List<(string name, Func<Stream> open)>();
        if (vmap != null) {
            foreach (var (idx, path) in vmap.ListTopLevelPaks()) {
                int capturedIdx = idx;
                pakEntries.Add((Path.GetFileName(path), () => vmap.OpenFileStream(capturedIdx)));
            }
        } else {
            foreach (string pak in Directory.GetFiles(romfsDir, "*.pak").OrderBy(p => Path.GetFileName(p), StringComparer.Ordinal)) {
                string capturedPath = pak;
                pakEntries.Add((Path.GetFileName(pak), () => new FileStream(capturedPath, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20)));
            }
        }
        var openMap = pakEntries.ToDictionary(x => x.name, x => x.open, StringComparer.Ordinal);

        var view = new Dictionary<ulong, (string pak, PakEnt ent)>();
        foreach (var (pakName, openPak) in pakEntries) {
            using var fs = openPak();
            byte[] h = new byte[16];
            if (fs.Read(h, 0, 16) < 16) continue;
            if (h[0] != 'K' || h[1] != 'P' || h[2] != 'K' || h[3] != 'A') continue;
            if (h[4] != 4 || BinaryPrimitives.ReadUInt16LittleEndian(h.AsSpan(6, 2)) != 0) continue;
            uint count = BinaryPrimitives.ReadUInt32LittleEndian(h.AsSpan(8, 4));
            byte[] tbl = new byte[count * 0x30];
            fs.ReadExactly(tbl, 0, tbl.Length);
            for (int i = 0; i < count; i++) {
                int o = i * 0x30;
                ulong lo = BinaryPrimitives.ReadUInt32LittleEndian(tbl.AsSpan(o, 4));
                ulong hi = BinaryPrimitives.ReadUInt32LittleEndian(tbl.AsSpan(o + 4, 4));
                ulong hash = lo | (hi << 32);
                long off = BinaryPrimitives.ReadInt64LittleEndian(tbl.AsSpan(o + 8, 8));
                long csz = BinaryPrimitives.ReadInt64LittleEndian(tbl.AsSpan(o + 16, 8));
                long usz = BinaryPrimitives.ReadInt64LittleEndian(tbl.AsSpan(o + 24, 8));
                long attr = BinaryPrimitives.ReadInt64LittleEndian(tbl.AsSpan(o + 32, 8));
                view[hash] = (pakName, new PakEnt { Hash = hash, Off = off, Csz = csz, Usz = usz, Attr = attr });
            }
        }

        var byPak = view.Values.GroupBy(x => x.pak).OrderBy(g => g.Key, StringComparer.Ordinal).ToList();
        int totalEnts = view.Count;
        int scanned = 0;
        var seen = new HashSet<(string, ulong)>();
        var result = new List<ShaderJobRec>(64000);
        byte[] headOut = new byte[4];
        byte[] rawBuf = new byte[1 << 20];
        var sw = Stopwatch.StartNew();
        long lastEmit = -1000;

        foreach (var grp in byPak) {
            var ents = grp.Select(x => x.ent).OrderBy(e => e.Off).ToList();
            using var fs = openMap[grp.Key]();
            string pakName = grp.Key;
            foreach (var e in ents) {
                scanned++;
                if (sw.ElapsedMilliseconds - lastEmit >= 250) {
                    int pm = (int)Math.Min(45, scanned * 45L / Math.Max(1, totalEnts));
                    Progress.Emit("shaders", pm, scanned, totalEnts, 0, $"Analisando {pakName} ({result.Count} shaders)...");
                    lastEmit = sw.ElapsedMilliseconds;
                }
                if (e.Usz < 0x10 || e.Csz <= 0 || e.Usz > (128L << 20)) continue;
                int comp = (int)(e.Attr & 0xF);
                // Fast probe: read 512 B first (handles >90% of entries); expand to 132 KiB only if Zstd block needs more bytes
                int probeMax = comp == 0 ? 4 : 512;
                int headRead = (int)Math.Min(e.Csz, probeMax);
                if (rawBuf.Length < headRead) rawBuf = new byte[headRead];
                fs.Seek(e.Off, SeekOrigin.Begin);
                fs.ReadExactly(rawBuf, 0, headRead);
                bool isSdf = false;
                if (comp == 0) {
                    isSdf = rawBuf[0] == 'S' && rawBuf[1] == 'D' && rawBuf[2] == 'F' && rawBuf[3] == 0;
                } else if (comp == 2) {
                    int got = NativeLib.ZstdDecompressHead(rawBuf, (nuint)headRead, headOut, 4);
                    if (got < 4 && headRead < e.Csz) {
                        int more = (int)Math.Min(e.Csz, 135168);
                        if (rawBuf.Length < more) rawBuf = new byte[more];
                        fs.Seek(e.Off, SeekOrigin.Begin);
                        fs.ReadExactly(rawBuf, 0, more);
                        headRead = more;
                        got = NativeLib.ZstdDecompressHead(rawBuf, (nuint)headRead, headOut, 4);
                    }
                    isSdf = got == 4 && headOut[0] == 'S' && headOut[1] == 'D' && headOut[2] == 'F' && headOut[3] == 0;
                } else if (comp == 1) {
                    try {
                        using var ds = new DeflateStream(new MemoryStream(rawBuf, 0, headRead), CompressionMode.Decompress);
                        int got = ds.Read(headOut, 0, 4);
                        isSdf = got == 4 && headOut[0] == 'S' && headOut[1] == 'D' && headOut[2] == 'F' && headOut[3] == 0;
                    } catch { }
                }
                if (!isSdf) continue;

                // Decompress entire SDF entry (reuse rawBuf directly if the whole compressed entry was already read!)
                byte[] compData;
                int compLen = (int)e.Csz;
                if (headRead == compLen) {
                    compData = rawBuf;
                } else {
                    compData = new byte[compLen];
                    Buffer.BlockCopy(rawBuf, 0, compData, 0, headRead);
                    fs.ReadExactly(compData, headRead, compLen - headRead);
                }
                byte[] sdf;
                if (comp == 0) {
                    sdf = compData == rawBuf ? rawBuf[..compLen] : compData;
                } else if (comp == 2) {
                    sdf = new byte[e.Usz];
                    long dec = NativeLib.ZstdDecompress(compData, (nuint)compLen, sdf, (nuint)sdf.Length);
                    if (dec != e.Usz) continue;
                } else if (comp == 1) {
                    sdf = new byte[e.Usz];
                    using var ds = new DeflateStream(new MemoryStream(compData, 0, compLen), CompressionMode.Decompress);
                    int p = 0;
                    while (p < sdf.Length) { int r = ds.Read(sdf, p, sdf.Length - p); if (r <= 0) break; p += r; }
                    if (p != sdf.Length) continue;
                } else continue;

                ExtractSdf(sdf, seen, result);
            }
        }

        // Add GS topology variants (0, 1, 2, 4)
        var gsExtras = new List<ShaderJobRec>();
        foreach (var r in result) {
            if (r.Stage != "gs") continue;
            foreach (int t in new[] { 0, 1, 2, 4 }) {
                ulong vk = r.BaseKey ^ ((ulong)(t + 1) * 0x9E3779B97F4A7C15UL);
                gsExtras.Add(new ShaderJobRec { BaseKey = r.BaseKey, OutKey = vk, Stage = "gs", GsInput = t, Ctl = r.Ctl, Code = r.Code });
            }
        }
        result.AddRange(gsExtras);

        // Save index atomically
        string tmp = indexPath + ".tmp";
        using (var bw = new BinaryWriter(new FileStream(tmp, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20))) {
            bw.Write(Encoding.ASCII.GetBytes("SID1"));
            bw.Write(result.Count);
            foreach (var r in result) {
                bw.Write(r.BaseKey);
                bw.Write(r.OutKey);
                bw.Write((byte)Array.IndexOf(SdfStages, r.Stage));
                bw.Write((sbyte)r.GsInput);
                bw.Write(r.Ctl.Length);
                bw.Write(r.Code.Length);
                bw.Write(r.Ctl);
                bw.Write(r.Code);
            }
            bw.Write(Encoding.ASCII.GetBytes("DONE"));
        }
        if (File.Exists(indexPath)) File.Delete(indexPath);
        File.Move(tmp, indexPath);
        Console.WriteLine($"INDEX_READY\t{result.Count}");
        return result;
    }

    static void ExtractSdf(byte[] d, HashSet<(string, ulong)> seen, List<ShaderJobRec> outList) {
        if (d.Length < 16) return;
        ushort ver = BinaryPrimitives.ReadUInt16LittleEndian(d.AsSpan(4, 2));
        ushort n = BinaryPrimitives.ReadUInt16LittleEndian(d.AsSpan(6, 2));
        if (ver == 0 && n == 0) return;
        if (ver != 1) return;
        for (int i = 0; i < n; i++) {
            int eOff = 0x10 + 0x108 * i + 0x10;
            if (eOff + 48 > d.Length) break;
            for (int s = 0; s < 6; s++) {
                ulong o = BinaryPrimitives.ReadUInt64LittleEndian(d.AsSpan(eOff + s * 8, 8));
                if (o == 0 || o + 8 > (ulong)d.Length) continue;
                int oi = (int)o;
                int nctl = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(oi, 4));
                int ncode = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(oi + 4, 4));
                if (nctl <= 0 || ncode <= 0 || oi + 8 + nctl + ncode > d.Length) continue;
                byte[] ctl = new byte[nctl];
                byte[] code = new byte[ncode];
                Buffer.BlockCopy(d, oi + 8, ctl, 0, nctl);
                Buffer.BlockCopy(d, oi + 8 + nctl, code, 0, ncode);
                if (ctl.Length < 4 || ctl[0] != 0x34 || ctl[1] != 0x12 || ctl[2] != 0x76 || ctl[3] != 0x98) continue;

                // key = first 8 bytes of SHA256(ctl + code) as big-endian u64
                byte[] hashInput = new byte[nctl + ncode];
                Buffer.BlockCopy(ctl, 0, hashInput, 0, nctl);
                Buffer.BlockCopy(code, 0, hashInput, nctl, ncode);
                byte[] digest = NativeLib.Sha256(hashInput);
                ulong key = BinaryPrimitives.ReadUInt64BigEndian(digest.AsSpan(0, 8));
                string st = SdfStages[s];
                if (!seen.Add((st, key))) continue;
                outList.Add(new ShaderJobRec { BaseKey = key, OutKey = key, Stage = st, GsInput = -1, Ctl = ctl, Code = code });
            }
        }
    }

    // ---------------- Phase 3B: Translation + Reflection (exact shader_vk.py parity) ----------------
    sealed class XfbBuf { public int Stride; public byte[] Words; }

    sealed class JobCfg {
        public string Stage;
        public byte[] Code, C1;
        public int[] Local = { 1, 1, 1 };
        public int Shared;
        public bool EarlyZ, SoftFloat64;
        public int GsInput = -1;
        public List<XfbBuf> Xfb;
        public Dictionary<int, AttributeType> Attr = new();
    }

    static (byte[] code, byte[] c1)? VertexAB(byte[] code, byte[] ctl) {
        if (code.Length < 0x80 || ctl.Length < 0x760) return null;
        if (code[0] != 0x78 || code[1] != 0x56 || code[2] != 0x34 || code[3] != 0x12) return null;
        uint w0 = BinaryPrimitives.ReadUInt32LittleEndian(code.AsSpan(0x30, 4));
        if ((w0 & 0x1F) != 1 || ((w0 >> 10) & 0xF) != 0) return null;
        uint aSph = BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x748, 4));
        uint aLen = BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x74C, 4));
        uint bSph = BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x754, 4));
        uint bLen = BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x758, 4));
        if (aSph == 0 && aLen == 0 && bSph == 0 && bLen == 0) return null;
        uint c1o = BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x700, 4));
        if (aSph != 0x30 || bSph != c1o + 0x30 || bSph < 0x80 || bSph + bLen > (uint)code.Length) return null;
        uint bw0 = BinaryPrimitives.ReadUInt32LittleEndian(code.AsSpan((int)bSph, 4));
        if ((bw0 & 0x1F) != 1 || ((bw0 >> 10) & 0xF) != 1 || (aLen - 0x50) % 32 != 0 || (bLen - 0x50) % 32 != 0) return null;

        uint[] sa = new uint[20], sb = new uint[20], sph = new uint[20];
        for (int i = 0; i < 20; i++) {
            sa[i] = BinaryPrimitives.ReadUInt32LittleEndian(code.AsSpan((int)aSph + i * 4, 4));
            sb[i] = BinaryPrimitives.ReadUInt32LittleEndian(code.AsSpan((int)bSph + i * 4, 4));
        }
        sph[0] = sb[0] | (sa[0] & ~(0xFu << 10));
        for (int i = 1; i <= 3; i++) sph[i] = Math.Max(sa[i] & 0xFFFFFFu, sb[i] & 0xFFFFFFu) | (sb[i] & ~0xFFFFFFu);
        sph[4] = sb[4];
        for (int i = 5; i < 20; i++) sph[i] = sa[i] | sb[i];

        byte[] av = new byte[aLen - 0x50];
        Buffer.BlockCopy(code, (int)aSph + 0x50, av, 0, av.Length);
        byte[] bv = new byte[bLen - 0x50];
        Buffer.BlockCopy(code, (int)bSph + 0x50, bv, 0, bv.Length);
        for (int o = 0; o < av.Length; o += 8) {
            if (o % 32 == 0) continue;
            ulong ins = BinaryPrimitives.ReadUInt64LittleEndian(av.AsSpan(o, 8));
            if ((ins >> 52) == 0xE30 && (ins & 0x1F) == 0xF) {
                ulong patched = (0xE24UL << 52) | (((ulong)(av.Length - (o + 8)) & 0xFFFFFFUL) << 20) | (ins & 0xFFFFFUL);
                BinaryPrimitives.WriteUInt64LittleEndian(av.AsSpan(o, 8), patched);
            }
        }
        byte[] outCode = new byte[0x30 + 80 + av.Length + bv.Length];
        Buffer.BlockCopy(code, 0, outCode, 0, 0x30);
        for (int i = 0; i < 20; i++) BinaryPrimitives.WriteUInt32LittleEndian(outCode.AsSpan(0x30 + i * 4, 4), sph[i]);
        Buffer.BlockCopy(av, 0, outCode, 0x80, av.Length);
        Buffer.BlockCopy(bv, 0, outCode, 0x80 + av.Length, bv.Length);
        int c1Len = code.Length - (int)(bSph + bLen);
        byte[] outC1 = new byte[Math.Max(0, c1Len)];
        if (c1Len > 0) Buffer.BlockCopy(code, (int)(bSph + bLen), outC1, 0, c1Len);
        return (outCode, outC1);
    }

    static List<XfbBuf> XfbLayout(byte[] ctl) {
        if (ctl.Length < 0x6EC) return null;
        ushort[] strides = new ushort[4];
        bool any = false;
        for (int b = 0; b < 4; b++) { strides[b] = BinaryPrimitives.ReadUInt16LittleEndian(ctl.AsSpan(0x6DC + b * 2, 2)); if (strides[b] != 0) any = true; }
        if (!any) return null;
        var outList = new List<XfbBuf>(4);
        for (int b = 0; b < 4; b++) {
            if (strides[b] == 0) { outList.Add(null); continue; }
            int n = ctl[0x6E8 + b];
            if (n == 0) return null;
            var words = new List<byte>();
            for (int i = 0; i < n; i++) {
                byte o = ctl[0xDC + 0x80 * b + i];
                byte k = ctl[0x4DC + 0x80 * b + i];
                if (o < 0x20 || o >= 0x40 || k < 1 || k > 4) return null;
                for (int c = 0; c < k; c++) words.Add((byte)(0x20 + 4 * (o - 0x20) + c));
            }
            if (4 * words.Count != strides[b]) return null;
            outList.Add(new XfbBuf { Stride = strides[b], Words = words.ToArray() });
        }
        return outList;
    }

    sealed class Accessor : IGpuAccessor {
        const int TexBase = 0x20, ImgBase = 0x120, ImgSlots = 8, SepTexBase = 0x168, SepTexSlot0 = 128, SampBase = 0x568;
        readonly JobCfg _j;
        readonly Dictionary<int, SamplerType> _imgTypes;
        int _binding = 1;
        public bool ImageQueryGuessed;
        public readonly SortedSet<int> Fetch1D = new();

        public Accessor(JobCfg j, Dictionary<int, SamplerType> imgTypes = null) { _j = j; _imgTypes = imgTypes; }

        public static Dictionary<int, SamplerType> ImageTypesOf(ShaderProgram p) {
            var types = new Dictionary<int, SamplerType>();
            foreach (var im in p.Info.Images)
                if (im.CbufSlot == 2 || im.CbufSlot < 0)
                    types[im.HandleIndex] = im.Type & (SamplerType.Mask | SamplerType.Array);
            return types;
        }

        public uint ConstantBuffer1Read(int offset) =>
            offset >= 0 && offset + 4 <= _j.C1.Length ? BinaryPrimitives.ReadUInt32LittleEndian(_j.C1.AsSpan(offset, 4)) : 0u;
        public SetBindingPair CreateConstantBufferBinding(int index) => new(0, _binding++);
        public SetBindingPair CreateImageBinding(int count, bool isBuffer) { int b = _binding; _binding += count; return new(0, b); }
        public SetBindingPair CreateStorageBufferBinding(int index) => new(0, _binding++);
        public SetBindingPair CreateTextureBinding(int count, bool isBuffer) { int b = _binding; _binding += count; return new(0, b); }
        public ReadOnlySpan<ulong> GetCode(ulong address, int minimumSize) => MemoryMarshal.Cast<byte, ulong>(_j.Code.AsSpan((int)address));
        public int QuerySamplerArrayLengthFromPool() => 32;
        public int QueryTextureArrayLengthFromBuffer(int slot) => 32;
        public int QueryTextureArrayLengthFromPool() => 32;

        static int Slot(int handle, int cbufSlot, bool image) {
            if (cbufSlot >= 0 && (cbufSlot & 0xFFFF) != 2) return -1;
            var (w0, w1, ty) = TextureHandle.UnpackOffsets(handle);
            int[] ws = ty == TextureHandleType.CombinedSampler || ty == TextureHandleType.SeparateConstantSamplerHandle ? new[] { w0 } : new[] { w0, w1 };
            foreach (int w in ws) {
                int b = w * 4;
                if (b % 8 != 0) continue;
                if (image && b >= ImgBase && b < ImgBase + 8 * ImgSlots) return (b - ImgBase) / 8;
                if (!image && b >= TexBase && b < SepTexBase) return (b - TexBase) / 8;
                if (!image && b >= SepTexBase && b < SampBase) return SepTexSlot0 + (b - SepTexBase) / 8;
            }
            return -1;
        }

        public SamplerType QuerySamplerType(int handle, int cbufSlot = -1) {
            int islot = Slot(handle, cbufSlot, true);
            if (islot >= 0 && cbufSlot < 0) {
                if (_imgTypes != null && _imgTypes.TryGetValue(handle, out var it)) return it;
                ImageQueryGuessed = true;
            }
            return SamplerType.Texture2D;
        }

        public void RecordTexelFetch1D(int handle) { int s = Slot(handle, -1, false); if (s >= 0) Fetch1D.Add(s); }
        public TextureFormat QueryTextureFormat(int handle, int cbufSlot = -1) => TextureFormat.R8G8B8A8Unorm;
        public int QueryComputeLocalSizeX() => _j.Local[0];
        public int QueryComputeLocalSizeY() => _j.Local[1];
        public int QueryComputeLocalSizeZ() => _j.Local[2];
        public int QueryComputeSharedMemorySize() => _j.Shared;
        public bool QueryGeometryInputFixed() => false;

        public GpuGraphicsState QueryGraphicsState() {
            Array32<AttributeType> attr = default;
            Array8<AttributeType> fout = default;
            foreach (var kv in _j.Attr) if (kv.Key >= 0 && kv.Key < 32) attr[kv.Key] = kv.Value;
            InputTopology topo = _j.GsInput >= 0 ? (InputTopology)_j.GsInput : InputTopology.Triangles;
            return new GpuGraphicsState(_j.EarlyZ, topo, false, TessPatchType.Triangles, TessSpacing.EqualSpacing,
                false, false, false, false, false, 1f, AlphaTestOp.Always, 0f, attr, false, fout, false,
                false, true, false);
        }

        public int QueryHostStorageBufferOffsetAlignment() => SbAlign;
        public bool QueryHasUnalignedStorageBuffer() => true;
        public int QueryHostSubgroupSize() => Subgroup;
        public int QueryHostGatherBiasPrecision() => GatherBias;
        public bool QueryHostSupportsGeometryShaderPassthrough() => false;
        public bool QueryTransformFeedbackEnabled() => _j.Xfb != null;
        public ReadOnlySpan<byte> QueryTransformFeedbackVaryingLocations(int bufferIndex) =>
            _j.Xfb != null && bufferIndex < _j.Xfb.Count && _j.Xfb[bufferIndex] != null ? _j.Xfb[bufferIndex].Words : ReadOnlySpan<byte>.Empty;
        public int QueryTransformFeedbackStride(int bufferIndex) =>
            _j.Xfb != null && bufferIndex < _j.Xfb.Count && _j.Xfb[bufferIndex] != null ? _j.Xfb[bufferIndex].Stride : 0;
        public bool QueryHostSupportsTextureShadowLod() => true;
        public bool QueryHostSupportsDepthClipControl() => false;
        public bool QueryHostReducedPrecision() => true;
        public bool QueryHostSupportsShaderFloat64() => !_j.SoftFloat64;
    }

    static bool UsesFloat64(byte[] spirv) {
        for (int i = 20; i + 12 <= spirv.Length;) {
            uint word = BinaryPrimitives.ReadUInt32LittleEndian(spirv.AsSpan(i, 4));
            if ((word & 0xFFFF) == 22 && (word >> 16) == 3 && BinaryPrimitives.ReadUInt32LittleEndian(spirv.AsSpan(i + 8, 4)) == 64) return true;
            i += Math.Max(1, (int)(word >> 16)) * 4;
        }
        return false;
    }

    static (byte[] spv, byte[] refl) TranslateShader(ShaderJobRec rec) {
        byte[] code = rec.Code, ctl = rec.Ctl;
        uint c1o = BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x700, 4));
        uint c1t = BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x704, 4));
        int s0 = (int)Math.Min((long)code.Length, c1o);
        int s1 = (int)Math.Min((long)code.Length, c1t);
        byte[] c1 = s1 > s0 ? code[s0..s1] : Array.Empty<byte>();

        if (rec.Stage == "vs") {
            var ab = VertexAB(code, ctl);
            if (ab != null) { code = ab.Value.code; c1 = ab.Value.c1; }
        }
        if (rec.Stage != "cs") {
            code = code[0x30..];
        } else if (code.Length >= 0x100 && code[0] == 0x79 && code[1] == 0x56 && code[2] == 0x34 && code[3] == 0x12) {
            code = code[0x100..];
        }

        var cfg = new JobCfg { Stage = rec.Stage, Code = code, C1 = c1, GsInput = rec.GsInput };
        if (rec.Stage == "cs" && ctl.Length >= 0x758) {
            cfg.Local = new[] {
                (int)BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x748, 4)),
                (int)BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x74C, 4)),
                (int)BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x750, 4))
            };
            int sh = (int)BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x754, 4));
            cfg.Shared = (sh + 15) / 16 * 16;
        }
        if (rec.Stage == "ps" && ctl.Length >= 0x71C)
            cfg.EarlyZ = (BinaryPrimitives.ReadUInt32LittleEndian(ctl.AsSpan(0x718, 4)) & 1) != 0;
        if (rec.Stage == "vs" || rec.Stage == "gs")
            cfg.Xfb = XfbLayout(ctl);

        var flags = rec.Stage == "cs" ? TranslationFlags.Compute : TranslationFlags.None;

        (ShaderProgram prog, Accessor acc) RunOnce(Dictionary<int, SamplerType> imgTypes) {
            var a = new Accessor(cfg, imgTypes);
            var ctx = Translator.CreateContext(0, a, new TranslationOptions(TargetLanguage.Spirv, TargetApi.Vulkan, flags));
            return (ctx.Translate(false), a);
        }

        var (p, acc) = RunOnce(null);
        Dictionary<int, SamplerType> imageTypes = null;
        if (acc.ImageQueryGuessed && (imageTypes = Accessor.ImageTypesOf(p)).Count > 0)
            (p, acc) = RunOnce(imageTypes);
        if (UsesFloat64(p.BinaryCode)) {
            cfg.SoftFloat64 = true;
            (p, acc) = RunOnce(imageTypes);
        }

        // Second pass for VS integer inputs (shader_vk.py int_inputs)
        if (rec.Stage == "vs") {
            var extra = IntInputs(p.BinaryCode);
            if (extra.Count > 0) {
                foreach (var kv in extra) cfg.Attr[kv.Key] = kv.Value;
                (p, acc) = RunOnce(imageTypes);
            }
        }

        byte[] spv = p.BinaryCode;
        if (rec.Stage == "cs" && rec.OutKey == RiseCullKey) spv = RiseCullSync(spv);

        var (binds, local, io) = SpirvBindings(spv);
        var sbufs = p.Info.SBuffers.OrderBy(x => x.Binding).ToList();
        var classified = new List<ClassBind>(binds.Count);
        foreach (var b in binds) classified.Add(Classify(rec.Stage, b, sbufs, acc.Fetch1D));

        uint[] hdr3 = rec.Stage == "cs"
            ? new[] { (uint)(local?[0] ?? cfg.Local[0]), (uint)(local?[1] ?? cfg.Local[1]), (uint)(local?[2] ?? cfg.Local[2]) }
            : rec.Stage == "vs" ? io[1]
            : rec.Stage == "ps" ? io[3]
            : new uint[] { 0, 0, 0 };

        byte[] refl = ReflBin(classified, cfg.C1, hdr3);
        return (spv, refl);
    }

    // ---------------- Rise compaction barrier patch (rise_cull_sync.py) ----------------
    static byte[] RiseCullSync(byte[] spv) {
        string sha = Convert.ToHexString(NativeLib.Sha256(spv)).ToLowerInvariant();
        if (sha != RiseCullOrigSha256) return spv;
        uint[] w = new uint[spv.Length / 4];
        Buffer.BlockCopy(spv, 0, w, 0, spv.Length);
        var o = new List<uint>(w.Length + 64);
        for (int k = 0; k < 5; k++) o.Add(w[k]);
        uint b0 = w[3];
        uint scope = b0, sem = b0 + 1, laneF = b0 + 2, lane = b0 + 3, bas = b0 + 4, done = b0 + 5,
             laneZero = b0 + 6, init = b0 + 7, initEnd = b0 + 8, tailF = b0 + 9, tailLane = b0 + 10;
        o[3] += 11;
        void Emit(uint op, params uint[] ops) { o.Add(((uint)(ops.Length + 1) << 16) | op); o.AddRange(ops); }
        bool constAdded = false;
        int moved = 0;
        for (int i = 5; i < w.Length;) {
            int len = (int)(w[i] >> 16);
            uint op = w[i] & 0xFFFF;
            uint a0 = len > 1 ? w[i + 1] : 0, a1 = len > 2 ? w[i + 2] : 0;
            if (op == 43 && !constAdded && a0 == 1) {
                Emit(43, 1, scope, 2);
                Emit(43, 1, sem, 0x108);
                constAdded = true;
            }
            if (op == 65 && a1 == 389) {
                Emit(61, 4, laneF, 61);
                Emit(124, 6, lane, laneF);
                Emit(170, 75, laneZero, lane, 331);
                Emit(247, initEnd, 0);
                Emit(250, laneZero, init, initEnd);
                Emit(248, init);
            }
            if (op == 61 && a1 == 395) { Emit(249, initEnd); Emit(248, initEnd); }
            if (op == 247 && a0 == 960) Emit(339, 47, 595, 593, 574);
            if (op == 339 && (a1 == 595 || a1 == 602 || a1 == 609 || a1 == 613)) {
                if (a1 != 595) Emit(83, 47, a1, 595);
                moved++;
            } else if (op == 62 && len == 3 && a0 == 78 && a1 == 1231) {
                Emit(61, 4, tailF, 61);
                Emit(124, 1, tailLane, tailF);
                Emit(130, 1, bas, 1228, tailLane);
                Emit(174, 75, done, bas, 1230);
                Emit(62, 78, done);
            } else {
                for (int k = 0; k < len; k++) o.Add(w[i + k]);
            }
            if (op == 248 && (a0 == 534 || a0 == 960 || a0 == 1040 || a0 == 1227))
                Emit(224, scope, scope, sem);
            i += len;
        }
        if (moved != 4) return spv;
        byte[] res = new byte[o.Count * 4];
        Buffer.BlockCopy(o.ToArray(), 0, res, 0, res.Length);
        return res;
    }

    // ---------------- SPIR-V inspection (int_inputs + spirv_bindings + classify + refl_bin) ----------------
    static Dictionary<int, AttributeType> IntInputs(byte[] spv) {
        uint[] w = new uint[spv.Length / 4]; Buffer.BlockCopy(spv, 0, w, 0, spv.Length);
        var ins = new List<(uint op, uint[] a)>();
        for (int i = 5; i < w.Length;) {
            int n = (int)(w[i] >> 16); if (n == 0) break;
            uint[] a = new uint[n - 1]; Array.Copy(w, i + 1, a, 0, n - 1);
            ins.Add((w[i] & 0xFFFF, a)); i += n;
        }
        var loc = new Dictionary<uint, uint>();
        var inputs = new HashSet<uint>();
        var signed = new Dictionary<uint, bool>();
        foreach (var (op, a) in ins) {
            if (op == 71 && a.Length > 2 && a[1] == 30) loc[a[0]] = a[2];
            else if (op == 59 && a.Length > 2 && a[2] == 1) inputs.Add(a[1]);
            else if (op == 21 && a.Length > 2) signed[a[0]] = a[2] != 0;
            else if (op == 23 && a.Length > 1 && signed.TryGetValue(a[1], out bool sg)) signed[a[0]] = sg;
        }
        var chain = new Dictionary<uint, uint>();
        foreach (var (op, a) in ins) if (op == 65 && a.Length > 2 && inputs.Contains(a[2])) chain[a[1]] = a[2];
        var loads = new Dictionary<uint, uint>();
        foreach (var (op, a) in ins) {
            if (op == 61 && a.Length > 2) {
                if (inputs.Contains(a[2])) loads[a[1]] = a[2];
                else if (chain.TryGetValue(a[2], out uint p)) loads[a[1]] = p;
            }
        }
        var uses = new Dictionary<uint, int>();
        var other = new HashSet<uint>();
        var sint = new HashSet<uint>();
        foreach (var (op, a) in ins) {
            if (op == 5 || op == 6 || op == 61 || op == 65 || op == 71 || op == 72) continue;
            int start = op == 124 ? 2 : 0;
            for (int k = start; k < a.Length; k++) {
                if (!loads.TryGetValue(a[k], out uint iv)) continue;
                if (op == 124) {
                    uses[iv] = uses.GetValueOrDefault(iv) + 1;
                    if (a.Length > 0 && signed.GetValueOrDefault(a[0])) sint.Add(iv);
                } else other.Add(iv);
            }
        }
        var res = new Dictionary<int, AttributeType>();
        foreach (var kv in uses)
            if (!other.Contains(kv.Key) && loc.TryGetValue(kv.Key, out uint l))
                res[(int)l] = sint.Contains(kv.Key) ? AttributeType.Sint : AttributeType.Uint;
        return res;
    }

    sealed class SpvBind {
        public string Name, Type;
        public uint Binding, Count, Arrayed, Ms, Fmt;
        public uint? Dim;
    }

    sealed class SpvType {
        public string Kind;
        public uint A, B, C, D, E;
    }

    static (List<SpvBind> binds, int[] local, Dictionary<uint, uint[]> io) SpirvBindings(byte[] spv) {
        uint[] w = new uint[spv.Length / 4]; Buffer.BlockCopy(spv, 0, w, 0, spv.Length);
        var names = new Dictionary<uint, string>();
        var deco = new Dictionary<uint, Dictionary<uint, uint>>();
        var types = new Dictionary<uint, SpvType>();
        var consts = new Dictionary<uint, uint>();
        var vars = new List<(uint vid, uint pt, uint sc)>();
        var scalars = new Dictionary<uint, char>();
        int[] local = null;

        for (int i = 5; i < w.Length;) {
            int n = (int)(w[i] >> 16); if (n == 0) break;
            uint op = w[i] & 0xFFFF;
            if (op == 5 && n >= 3) { // OpName
                byte[] nb = new byte[(n - 2) * 4];
                Buffer.BlockCopy(w, (i + 2) * 4, nb, 0, nb.Length);
                int z = Array.IndexOf(nb, (byte)0);
                names[w[i + 1]] = Encoding.UTF8.GetString(nb, 0, z < 0 ? nb.Length : z);
            } else if (op == 71 && n >= 3) { // OpDecorate
                if (!deco.TryGetValue(w[i + 1], out var d)) deco[w[i + 1]] = d = new();
                d[w[i + 2]] = n > 3 ? w[i + 3] : 1u;
            } else if (op == 32 && n >= 4) types[w[i + 1]] = new SpvType { Kind = "ptr", A = w[i + 2], B = w[i + 3] };
            else if (op == 28 && n >= 4) types[w[i + 1]] = new SpvType { Kind = "array", A = w[i + 2], B = w[i + 3] };
            else if (op == 29 && n >= 3) types[w[i + 1]] = new SpvType { Kind = "rarray", A = w[i + 2] };
            else if (op == 25 && n >= 9) types[w[i + 1]] = new SpvType { Kind = "image", A = w[i + 3], B = w[i + 7], C = w[i + 5], D = w[i + 6], E = w[i + 8] };
            else if (op == 27 && n >= 3) types[w[i + 1]] = new SpvType { Kind = "sampled", A = w[i + 2] };
            else if (op == 26 && n >= 2) types[w[i + 1]] = new SpvType { Kind = "sampler" };
            else if (op == 30 && n >= 2) types[w[i + 1]] = new SpvType { Kind = "struct" };
            else if (op == 43 && n == 4) consts[w[i + 2]] = w[i + 3];
            else if (op == 59 && n >= 4) vars.Add((w[i + 2], w[i + 1], w[i + 3]));
            else if (op == 16 && n >= 6 && w[i + 2] == 17) local = new[] { (int)w[i + 3], (int)w[i + 4], (int)w[i + 5] };
            else if (op == 21 && n >= 4) scalars[w[i + 1]] = w[i + 3] != 0 ? 'i' : 'u';
            else if (op == 22 && n >= 3) scalars[w[i + 1]] = 'f';
            else if (op == 23 && n >= 3) scalars[w[i + 1]] = scalars.GetValueOrDefault(w[i + 2], 'f');
            i += n;
        }

        var outList = new List<SpvBind>();
        foreach (var (vid, pt, sc) in vars) {
            if (!deco.TryGetValue(vid, out var d) || !d.TryGetValue(33, out uint bind)) continue;
            uint tid = types.TryGetValue(pt, out var ptT) ? ptT.B : 0;
            types.TryGetValue(tid, out var t);
            uint cnt = 1;
            while (t != null && (t.Kind == "array" || t.Kind == "rarray")) {
                cnt = t.Kind == "array" ? consts.GetValueOrDefault(t.B, 1u) : 0u;
                tid = t.A; types.TryGetValue(tid, out t);
            }
            string dt;
            if (sc == 2) dt = (deco.TryGetValue(tid, out var td) && td.ContainsKey(3)) ? "ssbo" : "ubo";
            else if (sc == 12) dt = "ssbo";
            else if (t?.Kind == "sampled") dt = (types.TryGetValue(t.A, out var it) && it.A == 5) ? "tbuf" : "sampled";
            else if (t?.Kind == "image") dt = (t.A == 5 && t.B == 2) ? "storage_tbuf" : t.B == 2 ? "storage" : t.A == 5 ? "tbuf" : "image";
            else if (t?.Kind == "sampler") dt = "sampler";
            else dt = "?";

            SpvType img = t?.Kind == "image" ? t : (t?.Kind == "sampled" && types.TryGetValue(t.A, out var it2) ? it2 : null);
            outList.Add(new SpvBind {
                Name = names.GetValueOrDefault(vid, ""),
                Binding = bind, Type = dt, Count = cnt,
                Dim = img?.A, Arrayed = img?.C ?? 0, Ms = img?.D ?? 0, Fmt = img?.E ?? 0
            });
        }

        var io = new Dictionary<uint, uint[]> { [1] = new uint[3], [3] = new uint[3] };
        foreach (var (vid, pt, sc) in vars) {
            if (!io.TryGetValue(sc, out var arr)) continue;
            if (!deco.TryGetValue(vid, out var d) || !d.TryGetValue(30, out uint loc) || loc >= 32) continue;
            uint tid = types.TryGetValue(pt, out var ptT) ? ptT.B : 0;
            while (types.TryGetValue(tid, out var t) && (t.Kind == "array" || t.Kind == "rarray")) tid = t.A;
            char k = scalars.GetValueOrDefault(tid, 'f');
            arr[0] |= 1u << (int)loc;
            if (k == 'i') arr[1] |= 1u << (int)loc;
            if (k == 'u') arr[2] |= 1u << (int)loc;
        }
        return (outList, local, io);
    }

    sealed class ClassBind {
        public SpvBind B;
        public string Kind = "?";
        public int? Reg, Bank, Off, Samp, SampId;
        public int[] SampUbo;
        public bool Rw, SampTex, Fetch1D;
    }

    static readonly Regex RxCbuf = new(@"^[a-z]+_c(\d+)$", RegexOptions.Compiled);
    static readonly Regex RxSbuf = new(@"^[a-z]+_s(\d+)$", RegexOptions.Compiled);
    static readonly Regex RxTex = new(@"^[a-z]+_([ti])\w*?_(?:cb(\d+)|tcb)_([0-9A-F]+)", RegexOptions.Compiled);
    static readonly Dictionary<string, int> SsboBase = new() { ["vs"] = 0x110, ["cs"] = 0x310, ["ps"] = 0x510 };

    static ClassBind Classify(string stage, SpvBind b, List<BufferDescriptor> sbufs, SortedSet<int> fetch1d) {
        var e = new ClassBind { B = b };
        string nm = b.Name;
        var mc = RxCbuf.Match(nm);
        if (mc.Success) {
            int n = int.Parse(mc.Groups[1].Value);
            if (n >= 3 && n <= 16) { e.Kind = "cbuf"; e.Reg = n - 3; }
            else if (n == 1) { e.Kind = "c1"; e.Bank = 1; }
            else { e.Kind = "drvcb"; e.Bank = n; }
            return e;
        }
        if (nm == "support_buffer") { e.Kind = "support"; return e; }
        var ms = RxSbuf.Match(nm);
        if (ms.Success) {
            int idx = int.Parse(ms.Groups[1].Value);
            BufferDescriptor? s = idx < sbufs.Count ? sbufs[idx] : null;
            int? off = s.HasValue && s.Value.SbCbSlot == 0 ? s.Value.SbCbOffset * 4 : null;
            e.Kind = "sbuf";
            e.Rw = s.HasValue && (((int)s.Value.Flags & 2) != 0);
            if (stage == "cs" && off.HasValue && off.Value >= 0x210 && off.Value < 0x310 && (off.Value - 0x210) % 16 == 0) {
                e.Kind = "ubo_ptr"; e.Reg = (off.Value - 0x210) / 16;
            } else if (s.HasValue && s.Value.SbCbSlot >= 3) {
                e.Kind = "sbuf_ubo"; e.Reg = s.Value.SbCbSlot - 3; e.Off = s.Value.SbCbOffset * 4;
            } else if (off.HasValue && SsboBase.TryGetValue(stage, out int bas) && off.Value >= bas && off.Value - bas < 0x100 && (off.Value - bas) % 16 == 0) {
                e.Reg = (off.Value - bas) / 16;
            }
            return e;
        }
        var mt = RxTex.Match(nm);
        if (mt.Success) {
            char kind = mt.Groups[1].Value[0];
            int slots = mt.Groups[2].Success ? int.Parse(mt.Groups[2].Value) : -1;
            uint h = Convert.ToUInt32(mt.Groups[3].Value, 16);
            int tb = slots >= 0 ? (slots & 0xFFFF) : 2;
            int sb = slots >= 0 && (slots >> 16) != 0 ? ((slots >> 16) - 1) : tb;
            int o0 = (int)(h & 0x3FFF), o1 = (int)((h >> 14) & 0x3FFF), ty = (int)(h >> 28);
            if (tb == 2) {
                int? SlotOf(int word, int bas, int cb) => cb == 2 && word * 4 >= bas && (word * 4 - bas) % 8 == 0 ? (word * 4 - bas) / 8 : null;
                int[] words = ty != 0 ? new[] { o0, o1 } : new[] { o0 };
                if (kind == 'i') {
                    e.Kind = b.Type == "storage_tbuf" ? "img_tbuf" : "img";
                    foreach (int x in words) if (x * 4 >= 0x120 && x * 4 < 0x120 + 64) { var s = SlotOf(x, 0x120, tb); if (s.HasValue) { e.Reg = s; break; } }
                    return e;
                }
                if (b.Count > 1 || b.Count == 0) { e.Kind = "tex_c2a"; if (ty == 0) e.Off = o0 * 4; return e; }
                int[] tw = ty == 3 ? new[] { o0 } : words;
                int? t = null;
                foreach (int x in tw) if (x * 4 < 0x168) { var s = SlotOf(x, 0x20, tb); if (s.HasValue) { t = s; break; } }
                if (!t.HasValue) foreach (int x in tw) if (x * 4 < 0x568) { var s = SlotOf(x, 0x168, tb); if (s.HasValue) { t = 128 + s.Value; break; } }
                e.Kind = b.Type == "tbuf" ? "tbuf" : "tex";
                e.Reg = t;
                if (ty == 3) e.SampId = o1;
                else if (ty != 0) { foreach (int x in words) if (x * 4 >= 0x568) { var s = SlotOf(x, 0x568, sb); if (s.HasValue) { e.Samp = s; break; } } }
                else e.SampTex = true;
                if (t.HasValue && e.Kind == "tex" && fetch1d.Contains(t.Value)) e.Fetch1D = true;
                return e;
            }
            if (tb >= 3 && tb <= 16 && (ty == 0 || ty == 1 || ty == 3) && !(ty == 1 && (sb < 3 || sb > 16))) {
                e.Kind = kind == 'i' ? "img_ubo" : b.Type == "tbuf" ? "tbuf_ubo" : "tex_ubo";
                e.Reg = tb - 3; e.Off = o0 * 4;
                if (ty == 3) e.SampId = o1;
                else if (ty == 1) e.SampUbo = new[] { sb - 3, o1 * 4 };
                else if (e.Kind == "tex_ubo") e.SampTex = true;
                return e;
            }
        }
        return e;
    }

    static readonly Dictionary<string, byte> KindId = new() {
        ["support"] = 0, ["cbuf"] = 1, ["c1"] = 2, ["drvcb"] = 3, ["sbuf"] = 4, ["ubo_ptr"] = 5, ["sbuf_ubo"] = 6,
        ["tex"] = 7, ["tbuf"] = 8, ["img"] = 9, ["img_tbuf"] = 10, ["tex_c2a"] = 11, ["tex_ubo"] = 12,
        ["tbuf_ubo"] = 13, ["img_ubo"] = 14, ["texd"] = 15, ["sampd"] = 16, ["?"] = 255
    };
    static readonly Dictionary<string, byte> DescId = new() {
        ["ubo"] = 0, ["ssbo"] = 1, ["sampled"] = 2, ["storage"] = 3, ["tbuf"] = 4, ["storage_tbuf"] = 5,
        ["image"] = 6, ["sampler"] = 7, ["?"] = 255
    };

    static byte[] ReflBin(List<ClassBind> binds, byte[] c1, uint[] hdr3) {
        byte[] buf = new byte[20 + binds.Count * 20 + c1.Length];
        BinaryPrimitives.WriteUInt32LittleEndian(buf.AsSpan(0, 4), (uint)binds.Count);
        BinaryPrimitives.WriteUInt32LittleEndian(buf.AsSpan(4, 4), (uint)c1.Length);
        BinaryPrimitives.WriteUInt32LittleEndian(buf.AsSpan(8, 4), hdr3[0]);
        BinaryPrimitives.WriteUInt32LittleEndian(buf.AsSpan(12, 4), hdr3[1]);
        BinaryPrimitives.WriteUInt32LittleEndian(buf.AsSpan(16, 4), hdr3[2]);
        int p = 20;
        foreach (var e in binds) {
            byte kind = KindId.GetValueOrDefault(e.Kind, (byte)255);
            byte desc = DescId.GetValueOrDefault(e.B.Type, (byte)255);
            byte dim = e.B.Dim.HasValue ? (byte)e.B.Dim.Value : (byte)255;
            byte flags = (byte)((e.B.Arrayed != 0 ? 1 : 0) | (e.B.Ms != 0 ? 2 : 0) | (e.Rw ? 4 : 0) | (e.Fetch1D ? 8 : 0));
            short reg = (short)(e.Kind == "drvcb" ? (e.Bank ?? 0) : (e.Reg ?? -1));
            int off = e.Off ?? -1;
            byte samp = 0; int sarg = 0;
            if (e.SampTex) samp = 1;
            else if (e.Samp.HasValue) { samp = 2; sarg = e.Samp.Value; }
            else if (e.SampId.HasValue) { samp = 3; sarg = e.SampId.Value; }
            else if (e.SampUbo != null) { samp = 4; sarg = e.SampUbo[0] | (e.SampUbo[1] << 8); }
            buf[p] = kind; buf[p + 1] = desc; buf[p + 2] = dim; buf[p + 3] = flags;
            BinaryPrimitives.WriteUInt16LittleEndian(buf.AsSpan(p + 4, 2), (ushort)e.B.Binding);
            BinaryPrimitives.WriteUInt16LittleEndian(buf.AsSpan(p + 6, 2), (ushort)e.B.Count);
            BinaryPrimitives.WriteInt16LittleEndian(buf.AsSpan(p + 8, 2), reg);
            buf[p + 10] = samp; buf[p + 11] = (byte)e.B.Fmt;
            BinaryPrimitives.WriteInt32LittleEndian(buf.AsSpan(p + 12, 4), off);
            BinaryPrimitives.WriteInt32LittleEndian(buf.AsSpan(p + 16, 4), sarg);
            p += 20;
        }
        if (c1.Length > 0) Buffer.BlockCopy(c1, 0, buf, p, c1.Length);
        return buf;
    }
}
