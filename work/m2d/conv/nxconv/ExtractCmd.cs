using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text;
using System.Text.Json;
using LibHac.Common;
using LibHac.Common.Keys;
using LibHac.Fs;
using LibHac.Fs.Fsa;
using LibHac.FsSystem;
using LibHac.Ncm;
using LibHac.Spl;
using LibHac.Tools.Fs;
using LibHac.Tools.FsSystem;
using LibHac.Tools.FsSystem.NcaUtils;
using LibHac.Tools.FsSystem.RomFs;
using LibHac.Tools.Ncm;
using Path = System.IO.Path;

static class ExtractCmd {
    const ulong RiseBaseId = 0x0100B04011742000UL;
    const ulong RisePatchId = 0x0100B04011742800UL;
    const uint RiseTargetVersion = 2228224; // 16.0.2

    sealed class LoadedPkg : IDisposable {
        public int SrcIndex;
        public string SourcePath;
        public LocalStorage Storage;
        public Dictionary<string, Nca> Ncas;
        public Dictionary<Nca, long> NcaOffsets;
        public List<Cnmt> Metas;
        public void Dispose() => Storage?.Dispose();
    }

    // Usage: nxconv inspect <prod.keys> <file1> [file2 ...]
    public static int Inspect(string[] args) {
        if (args.Length < 2) { Progress.Error("inspect <prod.keys> <file1> ..."); return 2; }
        KeySet ks = ExternalKeyReader.ReadKeyFile(args[0]);
        bool hasBase = false, hasPatch = false;
        uint patchVer = 0;
        string displayVer = "", gameName = "Monster Hunter Rise";
        long totalBytes = 0;
        var dlcIds = new HashSet<ulong>();
        int unreadable = 0;

        foreach (string path in args[1..]) {
            try {
                totalBytes += new FileInfo(path).Length;
                using var pkg = OpenPackage(ks, path, ncz: true, srcIndex: 0);
                foreach (var meta in pkg.Metas) {
                    if (meta.Type == ContentMetaType.Application && meta.TitleId == RiseBaseId) {
                        hasBase = true;
                        var ncas = Referenced(pkg.Ncas, meta, false);
                        var ctrl = Pick(ncas, NcaContentType.Control, RiseBaseId);
                        if (ctrl != null && string.IsNullOrEmpty(displayVer)) ReadNacpInfo(ctrl, ref gameName, ref displayVer);
                    } else if (meta.Type == ContentMetaType.Patch && meta.TitleId == RisePatchId) {
                        if (!hasPatch || meta.TitleVersion.Version >= patchVer) {
                            hasPatch = true;
                            patchVer = meta.TitleVersion.Version;
                            var ncas = Referenced(pkg.Ncas, meta, false);
                            var ctrl = Pick(ncas, NcaContentType.Control, RiseBaseId);
                            if (ctrl != null) ReadNacpInfo(ctrl, ref gameName, ref displayVer);
                        }
                    } else if (meta.Type == ContentMetaType.AddOnContent && (meta.TitleId & ~0xFFFUL) == ((RiseBaseId ^ 0x1000UL) & ~0xFFFUL)) {
                        dlcIds.Add(meta.TitleId);
                    }
                }
            } catch (Exception ex) {
                unreadable++;
                Console.Error.WriteLine($"inspect warn ({path}): {ex.Message}");
            }
        }

        var obj = new {
            base_found = hasBase,
            patch_found = hasPatch,
            patch_version = patchVer,
            is_1602 = hasPatch && patchVer == RiseTargetVersion,
            display = displayVer,
            name = gameName,
            dlc_count = dlcIds.Count,
            input_bytes = totalBytes,
            unreadable
        };
        Console.WriteLine("INSPECT\t" + JsonSerializer.Serialize(obj));
        return 0;
    }

    // Usage: nxconv extract <prod.keys> <out_dir> [--resume] [--allow-damaged] [--vmap <vmap_out> <keys_out>] -- <file1> [file2 ...]
    public static int Extract(string[] args) {
        if (args.Length < 3) { Progress.Error("extract <prod.keys> <out_dir> [--resume] [--vmap <vmap> <keys>] -- <files...>"); return 2; }
        string keysPath = args[0], outDir = args[1];
        bool resume = false, allowDamaged = false;
        string vmapOut = null, vmapKeysOut = null;
        var inputs = new List<string>();
        bool afterDash = false;
        for (int i = 2; i < args.Length; i++) {
            if (!afterDash && args[i] == "--") { afterDash = true; continue; }
            if (!afterDash && args[i] == "--resume") { resume = true; continue; }
            if (!afterDash && args[i] == "--allow-damaged") { allowDamaged = true; continue; }
            if (!afterDash && args[i] == "--vmap" && i + 2 < args.Length) {
                vmapOut = args[++i];
                vmapKeysOut = args[++i];
                continue;
            }
            inputs.Add(args[i]);
        }
        if (inputs.Count == 0) { Progress.Error("no input XCI/NSP files supplied"); return 2; }

        Progress.Emit("extract", 0, 0, 1, 0, "Abrindo arquivos do jogo...");
        KeySet ks = ExternalKeyReader.ReadKeyFile(keysPath);
        var opened = new List<LoadedPkg>();
        try {
            // First pass: open all containers (also imports all .tik common tickets into ks!)
            for (int si = 0; si < inputs.Count; si++) opened.Add(OpenPackage(ks, inputs[si], ncz: false, srcIndex: si));

            LoadedPkg basePkg = null; Cnmt baseMeta = null;
            LoadedPkg patchPkg = null; Cnmt patchMeta = null;
            var dlcs = new Dictionary<ulong, (LoadedPkg pkg, Cnmt meta)>();

            foreach (var pkg in opened) {
                foreach (var meta in pkg.Metas) {
                    if (meta.Type == ContentMetaType.Application && meta.TitleId == RiseBaseId) {
                        if (baseMeta == null || meta.TitleVersion.Version >= baseMeta.TitleVersion.Version) { basePkg = pkg; baseMeta = meta; }
                    } else if (meta.Type == ContentMetaType.Patch && meta.TitleId == RisePatchId) {
                        if (patchMeta == null || meta.TitleVersion.Version >= patchMeta.TitleVersion.Version) { patchPkg = pkg; patchMeta = meta; }
                    } else if (meta.Type == ContentMetaType.AddOnContent && (meta.TitleId & ~0xFFFUL) == ((RiseBaseId ^ 0x1000UL) & ~0xFFFUL)) {
                        if (!dlcs.TryGetValue(meta.TitleId, out var prev) || meta.TitleVersion.Version >= prev.meta.TitleVersion.Version)
                            dlcs[meta.TitleId] = (pkg, meta);
                    }
                }
            }

            if (basePkg == null) { Progress.Error("Jogo base Monster Hunter Rise (0100B04011742000) não encontrado nos arquivos selecionados."); return 3; }

            var baseNcas = Referenced(basePkg.Ncas, baseMeta, false);
            Nca baseProg = Pick(baseNcas, NcaContentType.Program, RiseBaseId) ?? throw new InvalidDataException("Program NCA ausente no jogo base");
            List<Nca> patchNcas = patchPkg != null ? Referenced(patchPkg.Ncas, patchMeta, false) : null;
            Nca updProg = patchNcas != null ? Pick(patchNcas, NcaContentType.Program, RiseBaseId) : null;
            Nca ctrl = (patchNcas != null ? Pick(patchNcas, NcaContentType.Control, RiseBaseId) : null) ?? Pick(baseNcas, NcaContentType.Control, RiseBaseId);

            Directory.CreateDirectory(outDir);
            string gameName = "Monster Hunter Rise", displayVer = patchMeta != null ? $"v{patchMeta.TitleVersion.Version}" : "1.0.0";
            if (ctrl != null) {
                byte[] nacp = ReadNacp(ctrl);
                File.WriteAllBytes(Path.Combine(outDir, "control.nacp"), nacp);
                ReadNacpInfo(ctrl, ref gameName, ref displayVer);
                string dataJson = JsonSerializer.Serialize(new {
                    title_id = $"{RiseBaseId:X16}",
                    name = gameName,
                    display = displayVer,
                    version = patchMeta?.TitleVersion.Version ?? 0
                }, new JsonSerializerOptions { WriteIndented = true });
                File.WriteAllText(Path.Combine(outDir, "nx2a-data.json"), dataJson, Encoding.UTF8);
            }

            // Open ExeFS & merged RomFS
            IFileSystem exefs = updProg != null
                ? baseProg.OpenFileSystemWithPatch(updProg, NcaSectionType.Code, IntegrityCheckLevel.ErrorOnInvalid)
                : baseProg.OpenFileSystem(NcaSectionType.Code, IntegrityCheckLevel.ErrorOnInvalid);
            var romfs = new RomFsFileSystem(updProg != null
                ? baseProg.OpenStorageWithPatch(updProg, NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid)
                : baseProg.OpenStorage(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid));
            Func<IFileSystem> lenientRomfs = () => new RomFsFileSystem(updProg != null
                ? baseProg.OpenStorageWithPatch(updProg, NcaSectionType.Data, IntegrityCheckLevel.IgnoreOnInvalid)
                : baseProg.OpenStorage(NcaSectionType.Data, IntegrityCheckLevel.IgnoreOnInvalid));

            // Decide if direct XCI/NSP reading (romfs.vmap) can be used instead of extracting 21 GB RomFS
            bool wantVmap = !string.IsNullOrEmpty(vmapOut) && !string.IsNullOrEmpty(vmapKeysOut);
            bool useVmap = false;
            long baseNcaOff = -1, patchNcaOff = -1;
            if (wantVmap) {
                bool baseOffOk = basePkg.NcaOffsets.TryGetValue(baseProg, out baseNcaOff) && baseNcaOff >= 0;
                bool patchOffOk = updProg == null || (patchPkg != null && patchPkg.NcaOffsets.TryGetValue(updProg, out patchNcaOff) && patchNcaOff >= 0);
                if (!baseOffOk || !patchOffOk) {
                    Console.Error.WriteLine($"[WARN] vmap fallback: NCA physical offset unavailable (base={baseNcaOff} patch={patchNcaOff})");
                } else if (!VmapBuilder.CanBuildDirect(baseProg, updProg, out string reason)) {
                    Console.Error.WriteLine($"[WARN] vmap fallback: {reason}");
                } else {
                    useVmap = true;
                }
            }

            // Pre-scan sizes for accurate byte progress bar
            var exeList = ListFiles(exefs);
            var romList = useVmap ? new List<DirectoryEntryEx>() : ListFiles(romfs);
            var sortedDlcs = dlcs.OrderBy(kv => kv.Key).ToList();
            long vmapBudget = useVmap ? 8L << 20 : 0L;
            long totalBytes = exeList.Sum(e => e.Size) + romList.Sum(e => e.Size) + vmapBudget + sortedDlcs.Count * 4096L;
            if (totalBytes <= 0) totalBytes = 1;

            long doneBytes = 0;
            var sw = Stopwatch.StartNew();
            long lastEmitMs = -1000;
            long rateStartBytes = 0;
            long rateStartMs = 0;
            long lastRateBps = 0;
            byte[] buf = new byte[4 << 20];
            var damaged = new List<string>();
            IFileSystem lenientFs = null;

            void Report(string label, bool force = false) {
                long ms = sw.ElapsedMilliseconds;
                if (!force && ms - lastEmitMs < 250) return;
                long dt = ms - rateStartMs;
                if (dt >= 500) {
                    lastRateBps = (long)((doneBytes - rateStartBytes) * 1000.0 / dt);
                    if (lastRateBps < 0) lastRateBps = 0;
                    rateStartBytes = doneBytes;
                    rateStartMs = ms;
                }
                int pm = (int)Math.Min(1000, doneBytes * 1000L / totalBytes);
                Progress.Emit("extract", pm, doneBytes, totalBytes, lastRateBps, label);
                lastEmitMs = ms;
            }

            void CopyList(IFileSystem fs, List<DirectoryEntryEx> list, string dstRoot, Func<IFileSystem> lenientFactory) {
                Directory.CreateDirectory(dstRoot);
                foreach (var e in list) {
                    string rel = e.FullPath.TrimStart('/');
                    string dst = Path.Combine(dstRoot, rel);
                    Directory.CreateDirectory(Path.GetDirectoryName(dst));
                    if (resume && File.Exists(dst) && new FileInfo(dst).Length == e.Size) {
                        doneBytes += e.Size;
                        Report(rel);
                        continue;
                    }
                    string part = dst + ".part";
                    using var f = new UniqueRef<IFile>();
                    fs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
                    try {
                        WriteWithProgress(f.Get, part, e.Size, buf, rel, delta => { doneBytes += delta; Report(rel); });
                    } catch (HorizonResultException hx) when (IsHashError(hx)) {
                        damaged.Add(e.FullPath);
                        if (!allowDamaged || lenientFactory == null) {
                            try { File.Delete(part); } catch { }
                            throw;
                        }
                        lenientFs ??= lenientFactory();
                        using var lf = new UniqueRef<IFile>();
                        lenientFs.OpenFile(ref lf.Ref, e.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
                        long already = new FileInfo(part).Exists ? new FileInfo(part).Length : 0;
                        doneBytes = Math.Max(0, doneBytes - already);
                        WriteWithProgress(lf.Get, part, e.Size, buf, rel, delta => { doneBytes += delta; Report(rel); });
                    }
                    if (File.Exists(dst)) File.Delete(dst);
                    File.Move(part, dst);
                }
            }

            // 1) ExeFS (~133 MB, fast)
            string exeDir = Path.Combine(outDir, "ExeFS");
            CopyList(exefs, exeList, exeDir, null);
            Progress.Event("EXEFS_READY", exeDir);

            // 2) RomFS: either direct virtual map (< 1 MB, instant) or full disk extraction (~21 GB)
            bool vmapBuilt = false;
            if (useVmap) {
                try {
                    bool reused = false;
                    if (resume && File.Exists(vmapOut) && File.Exists(vmapKeysOut)) {
                        try {
                            using var vr = new VmapReader(vmapOut, vmapKeysOut, inputs);
                            if (vr.FileCount > 0) reused = true;
                        } catch { }
                    }
                    if (!reused) {
                        Report("Mapeando RomFS direto...", force: true);
                        var builder = new VmapBuilder();
                        var res = builder.BuildAndVerify(
                            inputs,
                            basePkg.SrcIndex, baseNcaOff, baseProg,
                            patchPkg?.SrcIndex ?? -1, patchNcaOff, updProg,
                            romfs, vmapOut, vmapKeysOut);
                        Console.Error.WriteLine(
                            $"[vmap] OK: {res.NumFiles} files, {res.NumDirs} dirs, {res.NumExtents} extents, " +
                            $"{res.TotalBytes / (1024.0 * 1024.0 * 1024.0):F2} GB, verified {res.VerifiedSamples} samples");
                    }
                    doneBytes += vmapBudget;
                    vmapBuilt = true;
                    Report("RomFS mapeado", force: true);
                    Progress.Event("VMAP_READY", vmapOut);
                    Progress.Event("ROMFS_READY", vmapOut);
                } catch (Exception ex) {
                    Console.Error.WriteLine($"[WARN] vmap build/verify failed, falling back to full extract: {ex.Message}");
                    try { if (File.Exists(vmapOut)) File.Delete(vmapOut); } catch { }
                    try { if (File.Exists(vmapKeysOut)) File.Delete(vmapKeysOut); } catch { }
                }
            }
            if (!vmapBuilt) {
                if (romList.Count == 0) {
                    romList = ListFiles(romfs);
                    totalBytes = Math.Max(1, exeList.Sum(e => e.Size) + romList.Sum(e => e.Size) + sortedDlcs.Count * 4096L);
                }
                string romDir = Path.Combine(outDir, "RomFS");
                CopyList(romfs, romList, romDir, lenientRomfs);
                Progress.Event("ROMFS_READY", romDir);
            }

            // 3) DLCs (AOC)
            string aocRoot = Path.Combine(outDir, "aoc");
            Directory.CreateDirectory(aocRoot);
            int dlcIdx = 0;
            foreach (var (tid, (pkg, meta)) in sortedDlcs) {
                string ddir = Path.Combine(aocRoot, dlcIdx.ToString());
                string marker = Path.Combine(ddir, ".done");
                if (resume && File.Exists(marker)) {
                    dlcIdx++;
                    doneBytes += 4096;
                    Report($"DLC {dlcIdx}/{sortedDlcs.Count}");
                    continue;
                }
                var ncas = Referenced(pkg.Ncas, meta, true);
                Nca dataNca = Pick(ncas, NcaContentType.PublicData, tid) ?? Pick(ncas, NcaContentType.Data, tid);
                if (dataNca != null) {
                    var dfs = new RomFsFileSystem(dataNca.OpenStorage(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid));
                    var dlist = ListFiles(dfs);
                    CopyList(dfs, dlist, ddir, null);
                    File.WriteAllText(marker, $"{tid:X16}\n");
                }
                dlcIdx++;
                doneBytes += 4096;
                Report($"DLC {dlcIdx}/{sortedDlcs.Count}");
            }

            Report("Extração concluída", force: true);
            Progress.Emit("extract", 1000, totalBytes, totalBytes, lastRateBps, "Extração concluída");
            return 0;
        } finally {
            foreach (var p in opened) p.Dispose();
        }
    }

    static List<DirectoryEntryEx> ListFiles(IFileSystem fs) {
        var list = new List<DirectoryEntryEx>();
        foreach (var e in fs.EnumerateEntries("*", SearchOptions.RecurseSubdirectories))
            if (e.Type == DirectoryEntryType.File) list.Add(e);
        return list;
    }

    static void WriteWithProgress(IFile f, string partPath, long size, byte[] buf, string label, Action<long> onChunk) {
        using var o = new FileStream(partPath, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20);
        for (long off = 0; off < size;) {
            int want = (int)Math.Min(buf.Length, size - off);
            f.Read(out long got, off, buf.AsSpan(0, want), ReadOption.None).ThrowIfFailure();
            if (got <= 0) throw new IOException($"short read on {label} @{off}");
            o.Write(buf, 0, (int)got);
            off += got;
            onChunk(got);
        }
        o.Flush();
    }

    static bool IsHashError(HorizonResultException e) => e.ResultValue.Module == 2 && e.ResultValue.Description >= 4600 && e.ResultValue.Description < 4700;

    static LoadedPkg OpenPackage(KeySet ks, string path, bool ncz, int srcIndex) {
        var storage = new LocalStorage(path, FileAccess.Read);
        try {
            IStorage st0 = storage;
            long xciBaseOff = 0;
            byte[] magic = new byte[4]; st0.GetSize(out long size).ThrowIfFailure();
            if (size >= 0x104) st0.Read(0x100, magic).ThrowIfFailure();
            if (!magic.AsSpan().SequenceEqual("HEAD"u8) && size >= 0x1104) {
                st0.Read(0x1100, magic).ThrowIfFailure();
                if (magic.AsSpan().SequenceEqual("HEAD"u8)) {
                    xciBaseOff = 0x1000;
                    st0 = new SubStorage(st0, 0x1000, size - 0x1000);
                }
            }
            IFileSystem pfs;
            long[] partBaseCandidates;
            if (magic.AsSpan().SequenceEqual("HEAD"u8)) {
                var xci = new Xci(ks, st0);
                if (!xci.HasPartition(XciPartitionType.Secure)) throw new InvalidDataException($"XCI sem partição secure: {path}");
                var secPart = xci.OpenPartition(XciPartitionType.Secure);
                pfs = secPart;
                partBaseCandidates = new[] {
                    xciBaseOff + secPart.Offset,
                    xciBaseOff + xci.Header.RootPartitionOffset + secPart.Offset
                };
            } else {
                var p = new PartitionFileSystem(); p.Initialize(st0).ThrowIfFailure(); pfs = p;
                partBaseCandidates = new[] { 0L };
            }
            var ncas = new Dictionary<string, Nca>(StringComparer.OrdinalIgnoreCase);
            var ncaOffsets = new Dictionary<Nca, long>();
            foreach (DirectoryEntryEx e in pfs.EnumerateEntries("*", SearchOptions.Default)) {
                using var f = new UniqueRef<IFile>();
                pfs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
                IStorage st = f.Release().AsStorage();
                if (e.Name.EndsWith(".tik", StringComparison.OrdinalIgnoreCase)) {
                    byte[] t = new byte[0x2c0]; st.Read(0, t).ThrowIfFailure();
                    if (t[0x281] == 0)
                        ks.ExternalKeySet.Add(new RightsId(t.AsSpan(0x2a0, 0x10)), new AccessKey(t.AsSpan(0x180, 0x10)));
                } else if (e.Name.EndsWith(".nca", StringComparison.OrdinalIgnoreCase)) {
                    var nca = new Nca(ks, st);
                    ncas[e.Name.Split('.')[0]] = nca;
                    long physOff = ResolveVerifiedNcaOffset(storage, pfs, e.FullPath, nca, partBaseCandidates);
                    if (physOff >= 0) ncaOffsets[nca] = physOff;
                } else if (ncz && e.Name.EndsWith(".ncz", StringComparison.OrdinalIgnoreCase)) {
                    ncas[e.Name.Split('.')[0]] = new Nca(ks, st.Slice(0, 0x4000));
                }
            }
            var metas = new List<Cnmt>();
            foreach (Nca n in ncas.Values) {
                if (n.Header.ContentType != NcaContentType.Meta) continue;
                using IFileSystem fs = n.OpenFileSystem(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid);
                foreach (DirectoryEntryEx entry in fs.EnumerateEntries("*.cnmt", SearchOptions.Default)) {
                    using var f = new UniqueRef<IFile>();
                    fs.OpenFile(ref f.Ref, entry.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
                    using var stream = f.Release().AsStream();
                    metas.Add(new Cnmt(stream));
                }
            }
            return new LoadedPkg { SrcIndex = srcIndex, SourcePath = path, Storage = storage, Ncas = ncas, NcaOffsets = ncaOffsets, Metas = metas };
        } catch {
            storage.Dispose();
            throw;
        }
    }

    static long ResolveVerifiedNcaOffset(LocalStorage rawFile, IFileSystem pfs, string fullPath, Nca nca, long[] baseCandidates) {
        long relOff = -1;
        if (pfs is PartitionFileSystem pf) {
            if (pf.GetFileBaseOffset(out long o, fullPath.ToU8Span()).IsSuccess()) relOff = o;
        } else if (pfs is Sha256PartitionFileSystem spf) {
            if (spf.GetFileBaseOffset(out long o, fullPath.ToU8Span()).IsSuccess()) relOff = o;
        }
        if (relOff < 0) return -1;

        byte[] want = new byte[64];
        byte[] got = new byte[64];
        if (nca.BaseStorage.Read(0, want).IsFailure()) return -1;
        rawFile.GetSize(out long rawSize).ThrowIfFailure();

        foreach (long b in baseCandidates) {
            long cand = b + relOff;
            if (cand < 0 || cand + 64 > rawSize) continue;
            if (rawFile.Read(cand, got).IsSuccess() && want.AsSpan().SequenceEqual(got))
                return cand;
        }
        return -1;
    }

    static List<Nca> Referenced(Dictionary<string, Nca> package, Cnmt meta, bool dataOnly) {
        var result = new List<Nca>();
        foreach (CnmtContentEntry content in meta.ContentEntries) {
            if (content.Type == LibHac.Ncm.ContentType.DeltaFragment) continue;
            if (dataOnly && content.Type != LibHac.Ncm.ContentType.Data) continue;
            string id = Convert.ToHexString(content.NcaId);
            if (package.TryGetValue(id, out var nca)) result.Add(nca);
        }
        return result;
    }

    static Nca Pick(List<Nca> list, NcaContentType type, ulong? id = null) =>
        list.Where(n => n.Header.ContentType == type && (id == null || n.Header.TitleId == id))
            .OrderBy(n => n.Header.TitleId).FirstOrDefault();

    static byte[] ReadNacp(Nca ctrl) {
        IFileSystem fs = ctrl.OpenFileSystem(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid);
        using var f = new UniqueRef<IFile>();
        fs.OpenFile(ref f.Ref, "/control.nacp".ToU8Span(), OpenMode.Read).ThrowIfFailure();
        f.Get.GetSize(out long n).ThrowIfFailure();
        byte[] v = new byte[n]; f.Get.Read(out _, 0, v, ReadOption.None).ThrowIfFailure();
        return v;
    }

    static void ReadNacpInfo(Nca ctrl, ref string name, ref string display) {
        byte[] nacp = ReadNacp(ctrl);
        string dv = Encoding.ASCII.GetString(nacp, 0x3060, 0x10).TrimEnd('\0');
        if (!string.IsNullOrEmpty(dv)) display = dv;
        byte[] t = nacp; int n = nacp[0] | (nacp[1] << 8);
        if (n > 0 && n <= 0x2ffe) {
            try {
                using var z = new DeflateStream(new MemoryStream(nacp, 2, n), CompressionMode.Decompress);
                var m = new MemoryStream(); z.CopyTo(m);
                if (m.Length == 0x6000) t = m.ToArray();
            } catch { }
        }
        for (int i = 0; i < (t == nacp ? 16 : 32); i++) {
            int z = Array.IndexOf(t, (byte)0, i * 0x300, 0x200);
            int len = (z < 0 ? i * 0x300 + 0x200 : z) - i * 0x300;
            if (len > 0) { name = Encoding.UTF8.GetString(t, i * 0x300, len); break; }
        }
    }
}
