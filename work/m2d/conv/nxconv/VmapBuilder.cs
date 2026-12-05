using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using LibHac.Common;
using LibHac.Fs;
using LibHac.Fs.Fsa;
using LibHac.FsSystem;
using LibHac.Tools.FsSystem;
using LibHac.Tools.FsSystem.NcaUtils;
using LibHac.Tools.FsSystem.RomFs;
using Path = System.IO.Path;

static class VmapFormat {
    public const uint VmapMagic = 0x50414D56u; // "VMAP"
    public const uint VmkyMagic = 0x594B4D56u; // "VMKY"
    public const uint Version = 1u;
    public const uint KeyPlain = 0xFFFFu;
    public const uint KeyZero = 0xFFFEu;

    public static int CompareUtf8(string a, string b) {
        byte[] ba = Encoding.UTF8.GetBytes(a);
        byte[] bb = Encoding.UTF8.GetBytes(b);
        return ba.AsSpan().SequenceCompareTo(bb.AsSpan());
    }

    public static string NormalizeRelPath(string path) {
        if (string.IsNullOrEmpty(path)) return "";
        string s = path.Replace('\\', '/').Trim('/');
        while (s.Contains("//")) s = s.Replace("//", "/");
        return s;
    }
}

struct VmapExtent {
    public ulong VirtualOff;
    public ulong Length;
    public ulong SrcFileOff;
    public ulong CtrBase;
    public ulong UpperIv;
    public uint SrcIdx;
    public uint KeyIdx;
}

sealed class VmapBuilder {
    readonly List<byte[]> _keys = new();

    uint AddKey(byte[] key16) {
        if (key16 == null || key16.Length != 16) throw new ArgumentException("AES-128 key must be 16 bytes");
        for (int i = 0; i < _keys.Count; i++) {
            if (_keys[i].AsSpan().SequenceEqual(key16)) return (uint)i;
        }
        byte[] copy = new byte[16];
        Buffer.BlockCopy(key16, 0, copy, 0, 16);
        _keys.Add(copy);
        return (uint)(_keys.Count - 1);
    }

    struct IndirectSeg {
        public long VirtStart, VirtEnd, PhysOffset;
        public int StorageIdx;
    }

    struct CtrExSeg {
        public long Start, End;
        public uint Generation;
    }

    public sealed class BuildResult {
        public int NumFiles;
        public int NumDirs;
        public int NumExtents;
        public long TotalBytes;
        public int VerifiedSamples;
    }

    public static bool CanBuildDirect(Nca baseProg, Nca updProg, out string reason) {
        int secIdx = Nca.GetSectionIndexFromType(NcaSectionType.Data, baseProg.Header.ContentType);
        if (!baseProg.SectionExists(secIdx)) { reason = "base NCA missing Data section"; return false; }
        var baseHdr = baseProg.GetFsHeader(secIdx);
        if (baseHdr.ExistsSparseLayer() || baseHdr.ExistsCompressionLayer()) {
            reason = "base NCA uses sparse/compression layer";
            return false;
        }
        if (baseHdr.EncryptionType != NcaEncryptionType.AesCtr && baseHdr.EncryptionType != NcaEncryptionType.None) {
            reason = $"base NCA unsupported encryption {baseHdr.EncryptionType}";
            return false;
        }
        if (updProg != null) {
            if (!updProg.SectionExists(secIdx)) { reason = "patch NCA missing Data section"; return false; }
            var patchHdr = updProg.GetFsHeader(secIdx);
            if (patchHdr.ExistsSparseLayer() || patchHdr.ExistsCompressionLayer()) {
                reason = "patch NCA uses sparse/compression layer";
                return false;
            }
            if (patchHdr.EncryptionType != NcaEncryptionType.AesCtrEx &&
                patchHdr.EncryptionType != NcaEncryptionType.AesCtr &&
                patchHdr.EncryptionType != NcaEncryptionType.None) {
                reason = $"patch NCA unsupported encryption {patchHdr.EncryptionType}";
                return false;
            }
        }
        reason = "";
        return true;
    }

    public BuildResult BuildAndVerify(
        IReadOnlyList<string> sourcePaths,
        int baseSrcIdx, long baseNcaFileOff, Nca baseProg,
        int patchSrcIdx, long patchNcaFileOff, Nca updProg,
        RomFsFileSystem romFs,
        string vmapOutPath, string keysOutPath)
    {
        int secIdx = Nca.GetSectionIndexFromType(NcaSectionType.Data, baseProg.Header.ContentType);
        var baseFsHdr = baseProg.GetFsHeader(secIdx);
        long baseSecStart = baseProg.Header.GetSectionStartOffset(secIdx);
        uint baseKeyIdx = baseFsHdr.EncryptionType == NcaEncryptionType.None
            ? VmapFormat.KeyPlain
            : AddKey(baseProg.GetDecryptedKey(2));
        ulong baseUpperIv = baseFsHdr.Counter;

        bool hasPatch = updProg != null;
        bool isBktr = false;
        long patchSecStart = 0;
        uint patchKeyIdx = VmapFormat.KeyPlain;
        ulong patchUpperBase = 0;
        long ivfcDataOff = 0;

        List<IndirectSeg> indirectSegs = null;
        List<CtrExSeg> ctrExSegs = null;

        if (!hasPatch) {
            var ivfc = baseFsHdr.GetIntegrityInfoIvfc();
            ivfcDataOff = ivfc.GetLevelOffset(ivfc.LevelCount - 2);
        } else {
            var patchFsHdr = updProg.GetFsHeader(secIdx);
            patchSecStart = updProg.Header.GetSectionStartOffset(secIdx);
            patchKeyIdx = patchFsHdr.EncryptionType == NcaEncryptionType.None
                ? VmapFormat.KeyPlain
                : AddKey(updProg.GetDecryptedKey(2));
            patchUpperBase = patchFsHdr.Counter & 0xFFFFFFFF00000000UL;
            var ivfc = patchFsHdr.GetIntegrityInfoIvfc();
            ivfcDataOff = ivfc.GetLevelOffset(ivfc.LevelCount - 2);

            if (patchFsHdr.IsPatchSection()) {
                isBktr = true;
                IStorage rawPatch = baseProg.OpenRawStorageWithPatch(updProg, secIdx);
                if (rawPatch is not IndirectStorage ind)
                    throw new InvalidDataException($"Expected IndirectStorage from OpenRawStorageWithPatch, got {rawPatch.GetType().Name}");
                var indTable = (BucketTree)(typeof(IndirectStorage)
                    .GetMethod("GetEntryTable", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance)!
                    .Invoke(ind, null)!);
                indirectSegs = ReadIndirectTable(indTable);

                IStorage patchRaw = updProg.OpenRawStorage(secIdx);
                if (patchRaw is Aes128CtrExStorage ctrEx) {
                    var exTable = (BucketTree)(typeof(Aes128CtrExStorage)
                        .GetProperty("Table", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance)!
                        .GetValue(ctrEx)!);
                    ctrExSegs = ReadCtrExTable(exTable);
                } else {
                    // Fallback: single generation 0 (e.g. AesCtr or None on patch section)
                    long pSize = updProg.Header.GetSectionSize(secIdx);
                    ctrExSegs = new List<CtrExSeg> {
                        new CtrExSeg { Start = 0, End = pSize, Generation = (uint)(patchFsHdr.Counter & 0xFFFFFFFFUL) }
                    };
                }
            } else {
                // Standalone full RomFS in patch NCA (replaces base completely)
                baseSrcIdx = patchSrcIdx;
                baseNcaFileOff = patchNcaFileOff;
                baseSecStart = patchSecStart;
                baseKeyIdx = patchKeyIdx;
                baseUpperIv = patchFsHdr.Counter;
            }
        }

        // Collect all directories and files from RomFsFileSystem
        var dirPaths = new HashSet<string>(StringComparer.Ordinal) { "" };
        var fileEntries = new List<(string relPath, long romfsOff, long size)>();
        long romDataOff = romFs.Header.DataOffset;

        foreach (var e in romFs.EnumerateEntries("*", SearchOptions.RecurseSubdirectories)) {
            string rel = VmapFormat.NormalizeRelPath(e.FullPath);
            if (e.Type == DirectoryEntryType.Directory) {
                AddDirHierarchy(dirPaths, rel);
            } else if (e.Type == DirectoryEntryType.File) {
                int slash = rel.LastIndexOf('/');
                if (slash > 0) AddDirHierarchy(dirPaths, rel[..slash]);
                if (!romFs.FileTable.TryOpenFile(e.FullPath, out RomFileInfo info))
                    throw new InvalidDataException($"RomFS file table missing {e.FullPath}");
                fileEntries.Add((rel, romDataOff + info.Offset, info.Length));
            }
        }

        // Sort dirs and files by exact UTF-8 byte order (matches C strcmp!)
        var sortedDirs = dirPaths.ToList();
        sortedDirs.Sort(VmapFormat.CompareUtf8);
        var dirIndexMap = new Dictionary<string, int>(sortedDirs.Count, StringComparer.Ordinal);
        for (int i = 0; i < sortedDirs.Count; i++) dirIndexMap[sortedDirs[i]] = i;

        fileEntries.Sort((a, b) => VmapFormat.CompareUtf8(a.relPath, b.relPath));

        // Build extent list per file
        var allExtents = new List<VmapExtent>(fileEntries.Count * 4);
        var fileMeta = new List<(string relPath, string name, int parentIdx, uint firstExt, uint numExt, ulong size)>(fileEntries.Count);
        long totalBytes = 0;

        foreach (var (relPath, romfsOff, size) in fileEntries) {
            totalBytes += size;
            int slash = relPath.LastIndexOf('/');
            string parentPath = slash > 0 ? relPath[..slash] : "";
            string name = slash >= 0 ? relPath[(slash + 1)..] : relPath;
            int parentIdx = dirIndexMap[parentPath];
            uint firstExt = (uint)allExtents.Count;

            if (size > 0) {
                long vStart = ivfcDataOff + romfsOff;
                long vEnd = vStart + size;
                if (!isBktr) {
                    allExtents.Add(new VmapExtent {
                        VirtualOff = 0,
                        Length = (ulong)size,
                        SrcFileOff = (ulong)(baseNcaFileOff + baseSecStart + vStart),
                        CtrBase = (ulong)(baseSecStart + vStart),
                        UpperIv = baseUpperIv,
                        SrcIdx = (uint)baseSrcIdx,
                        KeyIdx = baseKeyIdx
                    });
                } else {
                    EmitBktrExtents(
                        vStart, vEnd,
                        indirectSegs, ctrExSegs,
                        baseSrcIdx, baseNcaFileOff, baseSecStart, baseKeyIdx, baseUpperIv,
                        patchSrcIdx, patchNcaFileOff, patchSecStart, patchKeyIdx, patchUpperBase,
                        allExtents);
                }
            }
            uint numExt = (uint)allExtents.Count - firstExt;
            fileMeta.Add((relPath, name, parentIdx, firstExt, numExt, (ulong)size));
        }

        // Write binary files atomically (.tmp -> move)
        WriteVmapFiles(vmapOutPath, keysOutPath, sourcePaths.Count, sortedDirs, dirIndexMap, fileMeta, allExtents);

        // Self-Verify Safety Gate: read back through VmapReader and compare byte-for-byte with LibHac RomFs!
        int samples = VerifyAgainstRomFs(vmapOutPath, keysOutPath, sourcePaths, romFs, fileMeta, allExtents);

        return new BuildResult {
            NumFiles = fileMeta.Count,
            NumDirs = sortedDirs.Count,
            NumExtents = allExtents.Count,
            TotalBytes = totalBytes,
            VerifiedSamples = samples
        };
    }

    static void AddDirHierarchy(HashSet<string> dirs, string rel) {
        if (string.IsNullOrEmpty(rel)) return;
        string cur = rel;
        while (!string.IsNullOrEmpty(cur)) {
            if (!dirs.Add(cur)) break;
            int slash = cur.LastIndexOf('/');
            cur = slash > 0 ? cur[..slash] : "";
        }
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    struct RawIndirectEntry {
        public long VirtualOffset;
        public long PhysicalOffset;
        public int StorageIndex;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    struct RawCtrExEntry {
        public long Offset;
        public int Reserved;
        public int Generation;
    }

    static List<IndirectSeg> ReadIndirectTable(BucketTree table) {
        var list = new List<IndirectSeg>();
        if (table.IsEmpty()) return list;
        table.GetOffsets(out BucketTree.Offsets offs).ThrowIfFailure();
        using var visitor = new BucketTree.Visitor();
        table.Find(ref visitor.Ref, offs.StartOffset).ThrowIfFailure();
        var raw = new List<RawIndirectEntry>();
        while (visitor.IsValid()) {
            raw.Add(visitor.Get<RawIndirectEntry>());
            if (!visitor.CanMoveNext()) break;
            visitor.MoveNext().ThrowIfFailure();
        }
        for (int i = 0; i < raw.Count; i++) {
            long start = raw[i].VirtualOffset;
            long end = (i + 1 < raw.Count) ? raw[i + 1].VirtualOffset : offs.EndOffset;
            if (end > start) {
                list.Add(new IndirectSeg {
                    VirtStart = start,
                    VirtEnd = end,
                    PhysOffset = raw[i].PhysicalOffset,
                    StorageIdx = raw[i].StorageIndex
                });
            }
        }
        return list;
    }

    static List<CtrExSeg> ReadCtrExTable(BucketTree table) {
        var list = new List<CtrExSeg>();
        if (table.IsEmpty()) return list;
        table.GetOffsets(out BucketTree.Offsets offs).ThrowIfFailure();
        using var visitor = new BucketTree.Visitor();
        table.Find(ref visitor.Ref, offs.StartOffset).ThrowIfFailure();
        var raw = new List<RawCtrExEntry>();
        while (visitor.IsValid()) {
            raw.Add(visitor.Get<RawCtrExEntry>());
            if (!visitor.CanMoveNext()) break;
            visitor.MoveNext().ThrowIfFailure();
        }
        for (int i = 0; i < raw.Count; i++) {
            long start = raw[i].Offset;
            long end = (i + 1 < raw.Count) ? raw[i + 1].Offset : offs.EndOffset;
            if (end > start) {
                list.Add(new CtrExSeg {
                    Start = start,
                    End = end,
                    Generation = (uint)raw[i].Generation
                });
            }
        }
        return list;
    }

    static int LowerBoundIndirect(List<IndirectSeg> segs, long pos) {
        int lo = 0, hi = segs.Count;
        while (lo < hi) {
            int mid = lo + ((hi - lo) >> 1);
            if (segs[mid].VirtEnd <= pos) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    static int LowerBoundCtrEx(List<CtrExSeg> segs, long pos) {
        int lo = 0, hi = segs.Count;
        while (lo < hi) {
            int mid = lo + ((hi - lo) >> 1);
            if (segs[mid].End <= pos) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    static void AppendCoalesced(List<VmapExtent> list, int fileStartCount, VmapExtent ext) {
        if (ext.Length == 0) return;
        if (list.Count > fileStartCount) {
            var prev = list[^1];
            if (prev.SrcIdx == ext.SrcIdx &&
                prev.KeyIdx == ext.KeyIdx &&
                prev.UpperIv == ext.UpperIv &&
                prev.VirtualOff + prev.Length == ext.VirtualOff &&
                prev.SrcFileOff + prev.Length == ext.SrcFileOff &&
                prev.CtrBase + prev.Length == ext.CtrBase) {
                prev.Length += ext.Length;
                list[^1] = prev;
                return;
            }
        }
        list.Add(ext);
    }

    static void EmitBktrExtents(
        long vFileStart, long vFileEnd,
        List<IndirectSeg> indirectSegs, List<CtrExSeg> ctrExSegs,
        int baseSrcIdx, long baseNcaFileOff, long baseSecStart, uint baseKeyIdx, ulong baseUpperIv,
        int patchSrcIdx, long patchNcaFileOff, long patchSecStart, uint patchKeyIdx, ulong patchUpperBase,
        List<VmapExtent> outExtents)
    {
        int fileStartCount = outExtents.Count;
        long cur = vFileStart;
        int ii = LowerBoundIndirect(indirectSegs, cur);

        while (cur < vFileEnd) {
            if (ii >= indirectSegs.Count)
                throw new InvalidDataException($"BKTR Indirect table ended before file offset {cur:#x} (need {vFileEnd:#x})");
            var seg = indirectSegs[ii];
            if (cur < seg.VirtStart)
                throw new InvalidDataException($"BKTR Indirect gap at {cur:#x} (next seg starts at {seg.VirtStart:#x})");

            long pieceEnd = Math.Min(vFileEnd, seg.VirtEnd);
            long pieceLen = pieceEnd - cur;
            long physStart = seg.PhysOffset + (cur - seg.VirtStart);

            if (seg.StorageIdx == 0) {
                AppendCoalesced(outExtents, fileStartCount, new VmapExtent {
                    VirtualOff = (ulong)(cur - vFileStart),
                    Length = (ulong)pieceLen,
                    SrcFileOff = (ulong)(baseNcaFileOff + baseSecStart + physStart),
                    CtrBase = (ulong)(baseSecStart + physStart),
                    UpperIv = baseUpperIv,
                    SrcIdx = (uint)baseSrcIdx,
                    KeyIdx = baseKeyIdx
                });
            } else if (seg.StorageIdx == 1) {
                long pCur = physStart;
                long pEnd = physStart + pieceLen;
                int ci = LowerBoundCtrEx(ctrExSegs, pCur);
                while (pCur < pEnd) {
                    if (ci >= ctrExSegs.Count)
                        throw new InvalidDataException($"BKTR CtrEx table ended before patch offset {pCur:#x}");
                    var ex = ctrExSegs[ci];
                    if (pCur < ex.Start)
                        throw new InvalidDataException($"BKTR CtrEx gap at {pCur:#x} (next starts at {ex.Start:#x})");
                    long subEnd = Math.Min(pEnd, ex.End);
                    long subLen = subEnd - pCur;
                    long subVirtOff = (cur - vFileStart) + (pCur - physStart);

                    AppendCoalesced(outExtents, fileStartCount, new VmapExtent {
                        VirtualOff = (ulong)subVirtOff,
                        Length = (ulong)subLen,
                        SrcFileOff = (ulong)(patchNcaFileOff + patchSecStart + pCur),
                        CtrBase = (ulong)(patchSecStart + pCur),
                        UpperIv = patchUpperBase | ex.Generation,
                        SrcIdx = (uint)patchSrcIdx,
                        KeyIdx = patchKeyIdx
                    });

                    pCur = subEnd;
                    if (pCur >= ex.End) ci++;
                }
            } else {
                throw new InvalidDataException($"Unexpected BKTR StorageIndex {seg.StorageIdx}");
            }

            cur = pieceEnd;
            if (cur >= seg.VirtEnd) ii++;
        }
    }

    void WriteVmapFiles(
        string vmapOutPath, string keysOutPath, int numSources,
        List<string> sortedDirs, Dictionary<string, int> dirIndexMap,
        List<(string relPath, string name, int parentIdx, uint firstExt, uint numExt, ulong size)> fileMeta,
        List<VmapExtent> allExtents)
    {
        // Build string table
        using var strMs = new MemoryStream();
        var strCache = new Dictionary<string, uint>(StringComparer.Ordinal);
        uint AddStr(string s) {
            if (strCache.TryGetValue(s, out uint off)) return off;
            off = (uint)strMs.Length;
            byte[] utf8 = Encoding.UTF8.GetBytes(s);
            strMs.Write(utf8, 0, utf8.Length);
            strMs.WriteByte(0);
            strCache[s] = off;
            return off;
        }

        var dirRecs = new List<(uint pathOff, uint nameOff, int parentIdx)>(sortedDirs.Count);
        foreach (string d in sortedDirs) {
            int parentIdx = -1;
            string name = "";
            if (d.Length > 0) {
                int slash = d.LastIndexOf('/');
                string parentPath = slash > 0 ? d[..slash] : "";
                name = slash >= 0 ? d[(slash + 1)..] : d;
                parentIdx = dirIndexMap[parentPath];
            }
            dirRecs.Add((AddStr(d), AddStr(name), parentIdx));
        }

        var fileRecs = new List<(uint pathOff, uint nameOff, int parentIdx, uint firstExt, uint numExt, ulong size)>(fileMeta.Count);
        foreach (var f in fileMeta) {
            fileRecs.Add((AddStr(f.relPath), AddStr(f.name), f.parentIdx, f.firstExt, f.numExt, f.size));
        }

        byte[] strtab = strMs.ToArray();

        // 1) Write keys file atomically
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(keysOutPath))!);
        string keysTmp = keysOutPath + ".tmp";
        using (var kw = new BinaryWriter(new FileStream(keysTmp, FileMode.Create, FileAccess.Write, FileShare.None))) {
            kw.Write(VmapFormat.VmkyMagic);
            kw.Write(VmapFormat.Version);
            kw.Write((uint)_keys.Count);
            kw.Write(0u);
            foreach (byte[] k in _keys) kw.Write(k);
            kw.Flush();
        }
        if (File.Exists(keysOutPath)) File.Delete(keysOutPath);
        File.Move(keysTmp, keysOutPath);

        // 2) Write vmap file atomically
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(vmapOutPath))!);
        string vmapTmp = vmapOutPath + ".tmp";
        using (var bw = new BinaryWriter(new FileStream(vmapTmp, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20))) {
            // Header (32 B)
            bw.Write(VmapFormat.VmapMagic);
            bw.Write(VmapFormat.Version);
            bw.Write((uint)numSources);
            bw.Write((uint)_keys.Count);
            bw.Write((uint)dirRecs.Count);
            bw.Write((uint)fileRecs.Count);
            bw.Write((uint)allExtents.Count);
            bw.Write((uint)strtab.Length);

            // Dirs (16 B each)
            foreach (var d in dirRecs) {
                bw.Write(d.pathOff);
                bw.Write(d.nameOff);
                bw.Write(d.parentIdx);
                bw.Write(0u);
            }

            // Files (32 B each)
            foreach (var f in fileRecs) {
                bw.Write(f.pathOff);
                bw.Write(f.nameOff);
                bw.Write(f.parentIdx);
                bw.Write(f.firstExt);
                bw.Write(f.numExt);
                bw.Write(0u);
                bw.Write(f.size);
            }

            // Extents (48 B each)
            foreach (var e in allExtents) {
                bw.Write(e.VirtualOff);
                bw.Write(e.Length);
                bw.Write(e.SrcFileOff);
                bw.Write(e.CtrBase);
                bw.Write(e.UpperIv);
                bw.Write(e.SrcIdx);
                bw.Write(e.KeyIdx);
            }

            // String table
            bw.Write(strtab);
            bw.Flush();
        }
        if (File.Exists(vmapOutPath)) File.Delete(vmapOutPath);
        File.Move(vmapTmp, vmapOutPath);
    }

    static int VerifyAgainstRomFs(
        string vmapPath, string keysPath, IReadOnlyList<string> sourcePaths,
        RomFsFileSystem romFs,
        List<(string relPath, string name, int parentIdx, uint firstExt, uint numExt, ulong size)> fileMeta,
        List<VmapExtent> allExtents)
    {
        using var vr = new VmapReader(vmapPath, keysPath, sourcePaths);
        byte[] bufA = new byte[4096];
        byte[] bufB = new byte[4096];
        int checkedSamples = 0;

        foreach (var f in fileMeta) {
            int fidx = vr.LookupFile(f.relPath);
            if (fidx < 0) throw new InvalidDataException($"Self-verify failed: LookupFile({f.relPath}) returned -1");
            if ((ulong)vr.GetFileSize(fidx) != f.size)
                throw new InvalidDataException($"Self-verify size mismatch on {f.relPath}: vmap={vr.GetFileSize(fidx)} expected={f.size}");
            if (f.size == 0) continue;

            using var rf = new UniqueRef<IFile>();
            romFs.OpenFile(ref rf.Ref, ("/" + f.relPath).ToU8Span(), OpenMode.Read).ThrowIfFailure();

            var offsets = new List<long> { 0 };
            if (f.size > 4096) offsets.Add((long)(f.size / 2) - 13); // intentionally unaligned!
            if (f.size > 8192) offsets.Add((long)f.size - 4096);

            // Also sample across extent boundaries (tests BKTR Base<->Patch and AesCtrEx transitions!)
            int extStep = Math.Max(1, (int)(f.numExt / 32));
            for (uint ei = 1; ei < f.numExt; ei += (uint)extStep) {
                long boundary = (long)allExtents[(int)(f.firstExt + ei)].VirtualOff;
                long off = Math.Max(0, boundary - 509); // intentionally unaligned crossing boundary
                if ((ulong)off < f.size) offsets.Add(off);
            }

            foreach (long off in offsets) {
                int len = (int)Math.Min(4096L, (long)f.size - off);
                if (len <= 0) continue;
                rf.Get.Read(out long gotA, off, bufA.AsSpan(0, len), ReadOption.None).ThrowIfFailure();
                int gotB = vr.Read(fidx, off, bufB.AsSpan(0, len));
                if (gotA != len || gotB != len || !bufA.AsSpan(0, len).SequenceEqual(bufB.AsSpan(0, len))) {
                    throw new InvalidDataException(
                        $"Self-verify DATA MISMATCH on {f.relPath} @{off:#x} len={len} (gotA={gotA}, gotB={gotB})");
                }
                checkedSamples++;
            }
        }
        return checkedSamples;
    }
}

sealed class VmapReader : IDisposable {
    sealed class FileRec {
        public string Path;
        public string Name;
        public int ParentIdx;
        public int FirstExt;
        public int NumExt;
        public long Size;
    }

    readonly FileStream[] _sources;
    readonly byte[][] _keys;
    readonly FileRec[] _files;
    readonly VmapExtent[] _extents;
    readonly object _ioLock = new();

    public VmapReader(string vmapPath, string keysPath, IReadOnlyList<string> sourcePaths) {
        byte[] kbytes = File.ReadAllBytes(keysPath);
        if (kbytes.Length < 16 || BinaryPrimitives.ReadUInt32LittleEndian(kbytes.AsSpan(0, 4)) != VmapFormat.VmkyMagic)
            throw new InvalidDataException("Invalid vmap.keys header");
        uint kcnt = BinaryPrimitives.ReadUInt32LittleEndian(kbytes.AsSpan(8, 4));
        if (kbytes.Length < 16 + kcnt * 16) throw new InvalidDataException("Truncated vmap.keys");
        _keys = new byte[kcnt][];
        for (uint i = 0; i < kcnt; i++) {
            byte[] k = new byte[16];
            Buffer.BlockCopy(kbytes, (int)(16 + i * 16), k, 0, 16);
            _keys[i] = k;
        }

        byte[] vbytes = File.ReadAllBytes(vmapPath);
        if (vbytes.Length < 32 || BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(0, 4)) != VmapFormat.VmapMagic)
            throw new InvalidDataException("Invalid romfs.vmap header");
        uint ver = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(4, 4));
        if (ver != VmapFormat.Version) throw new InvalidDataException($"Unsupported vmap version {ver}");
        uint numSources = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(8, 4));
        uint numKeys = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(12, 4));
        uint numDirs = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(16, 4));
        uint numFiles = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(20, 4));
        uint numExtents = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(24, 4));
        uint strtabLen = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(28, 4));
        if (numKeys != kcnt) throw new InvalidDataException("vmap key count mismatch");
        if (sourcePaths.Count < numSources) throw new InvalidDataException($"Need {numSources} source files, got {sourcePaths.Count}");

        int pos = 32;
        pos += (int)numDirs * 16; // skip dirs
        int filesPos = pos;
        pos += (int)numFiles * 32;
        int extsPos = pos;
        pos += (int)numExtents * 48;
        int strPos = pos;
        if (vbytes.Length < strPos + (int)strtabLen) throw new InvalidDataException("Truncated romfs.vmap");

        string ReadStr(uint off) {
            int start = strPos + (int)off;
            int end = Array.IndexOf(vbytes, (byte)0, start, (int)(strtabLen - off));
            if (end < 0) end = strPos + (int)strtabLen;
            return Encoding.UTF8.GetString(vbytes, start, end - start);
        }

        _files = new FileRec[numFiles];
        for (int i = 0; i < numFiles; i++) {
            int o = filesPos + i * 32;
            uint pOff = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(o, 4));
            uint nOff = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(o + 4, 4));
            int parentIdx = BinaryPrimitives.ReadInt32LittleEndian(vbytes.AsSpan(o + 8, 4));
            int firstExt = (int)BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(o + 12, 4));
            int numExt = (int)BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(o + 16, 4));
            long size = (long)BinaryPrimitives.ReadUInt64LittleEndian(vbytes.AsSpan(o + 24, 8));
            _files[i] = new FileRec {
                Path = ReadStr(pOff), Name = ReadStr(nOff), ParentIdx = parentIdx,
                FirstExt = firstExt, NumExt = numExt, Size = size
            };
        }

        _extents = new VmapExtent[numExtents];
        for (int i = 0; i < numExtents; i++) {
            int o = extsPos + i * 48;
            _extents[i] = new VmapExtent {
                VirtualOff = BinaryPrimitives.ReadUInt64LittleEndian(vbytes.AsSpan(o, 8)),
                Length     = BinaryPrimitives.ReadUInt64LittleEndian(vbytes.AsSpan(o + 8, 8)),
                SrcFileOff = BinaryPrimitives.ReadUInt64LittleEndian(vbytes.AsSpan(o + 16, 8)),
                CtrBase    = BinaryPrimitives.ReadUInt64LittleEndian(vbytes.AsSpan(o + 24, 8)),
                UpperIv    = BinaryPrimitives.ReadUInt64LittleEndian(vbytes.AsSpan(o + 32, 8)),
                SrcIdx     = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(o + 40, 4)),
                KeyIdx     = BinaryPrimitives.ReadUInt32LittleEndian(vbytes.AsSpan(o + 44, 4))
            };
        }

        _sources = new FileStream[numSources];
        for (int i = 0; i < numSources; i++) {
            _sources[i] = new FileStream(sourcePaths[i], FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20);
        }
    }

    public int FileCount => _files.Length;
    public string GetFilePath(int idx) => _files[idx].Path;
    public string GetFileName(int idx) => _files[idx].Name;
    public long GetFileSize(int idx) => _files[idx].Size;

    public List<(int idx, string path)> ListTopLevelPaks() {
        var list = new List<(int, string)>();
        for (int i = 0; i < _files.Length; i++) {
            if (_files[i].ParentIdx == 0 && _files[i].Name.EndsWith(".pak", StringComparison.OrdinalIgnoreCase))
                list.Add((i, _files[i].Path));
        }
        list.Sort((a, b) => string.CompareOrdinal(a.Item2, b.Item2));
        return list;
    }

    public int LookupFile(string relPath) {
        string norm = VmapFormat.NormalizeRelPath(relPath);
        int lo = 0, hi = _files.Length;
        while (lo < hi) {
            int mid = lo + ((hi - lo) >> 1);
            int cmp = VmapFormat.CompareUtf8(norm, _files[mid].Path);
            if (cmp == 0) return mid;
            if (cmp < 0) hi = mid;
            else lo = mid + 1;
        }
        return -1;
    }

    public Stream OpenFileStream(int fileIdx) => new VmapFileStream(this, fileIdx);

    public int Read(int fileIdx, long offset, Span<byte> dst) {
        var f = _files[fileIdx];
        if (offset < 0 || offset >= f.Size || dst.Length == 0) return 0;
        int want = (int)Math.Min(dst.Length, f.Size - offset);

        int first = f.FirstExt, count = f.NumExt;
        int lo = 0, hi = count;
        while (lo < hi) {
            int mid = lo + ((hi - lo) >> 1);
            var e = _extents[first + mid];
            if ((long)(e.VirtualOff + e.Length) <= offset) lo = mid + 1;
            else hi = mid;
        }

        int ei = lo;
        long cur = offset;
        int done = 0;

        while (done < want) {
            int rem = want - done;
            if (ei >= count) {
                dst.Slice(done, rem).Clear();
                done += rem;
                break;
            }
            var e = _extents[first + ei];
            if ((ulong)cur < e.VirtualOff) {
                int take = (int)Math.Min((ulong)rem, e.VirtualOff - (ulong)cur);
                dst.Slice(done, take).Clear();
                cur += take;
                done += take;
                continue;
            }
            ulong delta = (ulong)cur - e.VirtualOff;
            int chunk = (int)Math.Min((ulong)rem, e.Length - delta);
            var slice = dst.Slice(done, chunk);

            if (e.KeyIdx == VmapFormat.KeyZero) {
                slice.Clear();
            } else {
                lock (_ioLock) {
                    var fs = _sources[e.SrcIdx];
                    fs.Seek((long)(e.SrcFileOff + delta), SeekOrigin.Begin);
                    int got = 0;
                    while (got < chunk) {
                        int r = fs.Read(slice.Slice(got));
                        if (r <= 0) throw new EndOfStreamException($"Short read on vmap source {e.SrcIdx}");
                        got += r;
                    }
                }
                if (e.KeyIdx != VmapFormat.KeyPlain && slice.Length > 0) {
                    NativeLib.Aes128CtrXor(_keys[e.KeyIdx], e.UpperIv, e.CtrBase + delta, ref MemoryMarshal.GetReference(slice), (nuint)slice.Length);
                }
            }

            cur += chunk;
            done += chunk;
            if ((ulong)cur >= e.VirtualOff + e.Length) ei++;
        }

        return done;
    }

    public void Dispose() {
        foreach (var s in _sources) s?.Dispose();
    }

    sealed class VmapFileStream : Stream {
        readonly VmapReader _r;
        readonly int _idx;
        readonly long _len;
        long _pos;

        public VmapFileStream(VmapReader r, int idx) {
            _r = r; _idx = idx; _len = r.GetFileSize(idx);
        }

        public override bool CanRead => true;
        public override bool CanSeek => true;
        public override bool CanWrite => false;
        public override long Length => _len;
        public override long Position {
            get => _pos;
            set => _pos = value;
        }
        public override int Read(byte[] buffer, int offset, int count) => Read(buffer.AsSpan(offset, count));
        public override int Read(Span<byte> buffer) {
            int n = _r.Read(_idx, _pos, buffer);
            _pos += n;
            return n;
        }
        public override long Seek(long offset, SeekOrigin origin) {
            long target = origin switch {
                SeekOrigin.Begin => offset,
                SeekOrigin.Current => _pos + offset,
                SeekOrigin.End => _len + offset,
                _ => throw new ArgumentOutOfRangeException(nameof(origin))
            };
            if (target < 0) throw new IOException("Negative seek");
            _pos = target;
            return _pos;
        }
        public override void Flush() { }
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    }
}
