// SPDX-License-Identifier: GPL-3.0+

using System;
using System.Collections;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace OmegaFrontendTraceRunner
{
    internal static class NativeMethods
    {
        internal const uint CREATE_SUSPENDED = 0x00000004;
        internal const uint CREATE_UNICODE_ENVIRONMENT = 0x00000400;
        internal const uint EXTENDED_STARTUPINFO_PRESENT = 0x00080000;
        internal const uint JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000;
        internal const uint WAIT_OBJECT_0 = 0x00000000;
        internal const uint WAIT_TIMEOUT = 0x00000102;
        internal const uint WAIT_FAILED = 0xFFFFFFFF;
        internal const uint STILL_ACTIVE = 259;
        internal const uint RESUME_FAILED = 0xFFFFFFFF;
        internal const int ERROR_INSUFFICIENT_BUFFER = 122;
        internal const int JobObjectBasicAccountingInformationClass = 1;
        internal const int JobObjectExtendedLimitInformationClass = 9;
        internal static readonly IntPtr PROC_THREAD_ATTRIBUTE_JOB_LIST = new IntPtr(0x0002000D);
        internal static readonly IntPtr PROC_THREAD_ATTRIBUTE_HANDLE_LIST = new IntPtr(0x00020002);
        internal const uint FILE_LIST_DIRECTORY = 0x00000001;
        internal const uint FILE_READ_ATTRIBUTES = 0x00000080;
        internal const uint DELETE = 0x00010000;
        internal const uint FILE_SHARE_READ = 0x00000001;
        internal const uint FILE_SHARE_WRITE = 0x00000002;
        internal const uint FILE_SHARE_DELETE = 0x00000004;
        internal const uint CREATE_NEW = 1;
        internal const uint OPEN_EXISTING = 3;
        internal const uint FILE_ATTRIBUTE_NORMAL = 0x00000080;
        internal const uint FILE_ATTRIBUTE_DIRECTORY = 0x00000010;
        internal const uint FILE_ATTRIBUTE_REPARSE_POINT = 0x00000400;
        internal const uint FILE_FLAG_WRITE_THROUGH = 0x80000000;
        internal const uint FILE_FLAG_BACKUP_SEMANTICS = 0x02000000;
        internal const uint FILE_FLAG_OPEN_REPARSE_POINT = 0x00200000;
        internal const uint FILE_FLAG_DELETE_ON_CLOSE = 0x04000000;
        internal const uint FILE_FLAG_SEQUENTIAL_SCAN = 0x08000000;
        internal const uint GENERIC_READ = 0x80000000;
        internal const uint GENERIC_WRITE = 0x40000000;
        internal const uint FILE_WRITE_ATTRIBUTES = 0x00000100;
        internal const int FileRenameInfo = 3;
        internal const int FileDispositionInfo = 4;

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        internal struct StartupInfo
        {
            internal int cb;
            internal string lpReserved;
            internal string lpDesktop;
            internal string lpTitle;
            internal uint dwX;
            internal uint dwY;
            internal uint dwXSize;
            internal uint dwYSize;
            internal uint dwXCountChars;
            internal uint dwYCountChars;
            internal uint dwFillAttribute;
            internal uint dwFlags;
            internal ushort wShowWindow;
            internal ushort cbReserved2;
            internal IntPtr lpReserved2;
            internal IntPtr hStdInput;
            internal IntPtr hStdOutput;
            internal IntPtr hStdError;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct StartupInfoEx
        {
            internal StartupInfo StartupInfo;
            internal IntPtr lpAttributeList;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct ProcessInformation
        {
            internal IntPtr hProcess;
            internal IntPtr hThread;
            internal uint dwProcessId;
            internal uint dwThreadId;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct JobObjectBasicLimitInformation
        {
            internal long PerProcessUserTimeLimit;
            internal long PerJobUserTimeLimit;
            internal uint LimitFlags;
            internal UIntPtr MinimumWorkingSetSize;
            internal UIntPtr MaximumWorkingSetSize;
            internal uint ActiveProcessLimit;
            internal UIntPtr Affinity;
            internal uint PriorityClass;
            internal uint SchedulingClass;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct IoCounters
        {
            internal ulong ReadOperationCount;
            internal ulong WriteOperationCount;
            internal ulong OtherOperationCount;
            internal ulong ReadTransferCount;
            internal ulong WriteTransferCount;
            internal ulong OtherTransferCount;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct JobObjectExtendedLimitInformation
        {
            internal JobObjectBasicLimitInformation BasicLimitInformation;
            internal IoCounters IoInfo;
            internal UIntPtr ProcessMemoryLimit;
            internal UIntPtr JobMemoryLimit;
            internal UIntPtr PeakProcessMemoryUsed;
            internal UIntPtr PeakJobMemoryUsed;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct JobObjectBasicAccountingInformation
        {
            internal long TotalUserTime;
            internal long TotalKernelTime;
            internal long ThisPeriodTotalUserTime;
            internal long ThisPeriodTotalKernelTime;
            internal uint TotalPageFaultCount;
            internal uint TotalProcesses;
            internal uint ActiveProcesses;
            internal uint TotalTerminatedProcesses;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct ByHandleFileInformation
        {
            internal uint FileAttributes;
            internal System.Runtime.InteropServices.ComTypes.FILETIME CreationTime;
            internal System.Runtime.InteropServices.ComTypes.FILETIME LastAccessTime;
            internal System.Runtime.InteropServices.ComTypes.FILETIME LastWriteTime;
            internal uint VolumeSerialNumber;
            internal uint FileSizeHigh;
            internal uint FileSizeLow;
            internal uint NumberOfLinks;
            internal uint FileIndexHigh;
            internal uint FileIndexLow;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct FileDispositionInformation
        {
            [MarshalAs(UnmanagedType.U1)]
            internal bool DeleteFile;
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        internal static extern IntPtr CreateJobObjectW(IntPtr jobAttributes, string name);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool SetInformationJobObject(
            IntPtr job,
            int informationClass,
            ref JobObjectExtendedLimitInformation information,
            uint informationLength);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool InitializeProcThreadAttributeList(
            IntPtr attributeList,
            int attributeCount,
            int flags,
            ref IntPtr size);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool UpdateProcThreadAttribute(
            IntPtr attributeList,
            uint flags,
            IntPtr attribute,
            IntPtr value,
            IntPtr size,
            IntPtr previousValue,
            IntPtr returnSize);

        [DllImport("kernel32.dll")]
        internal static extern void DeleteProcThreadAttributeList(IntPtr attributeList);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool CreateProcessW(
            string applicationName,
            StringBuilder commandLine,
            IntPtr processAttributes,
            IntPtr threadAttributes,
            [MarshalAs(UnmanagedType.Bool)] bool inheritHandles,
            uint creationFlags,
            IntPtr environment,
            string currentDirectory,
            ref StartupInfoEx startupInfo,
            out ProcessInformation processInformation);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool TerminateJobObject(IntPtr job, uint exitCode);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool QueryInformationJobObject(
            IntPtr job,
            int informationClass,
            out JobObjectBasicAccountingInformation information,
            uint informationLength,
            out uint returnLength);

        [DllImport("kernel32.dll", SetLastError = true)]
        internal static extern uint ResumeThread(IntPtr thread);

        [DllImport("kernel32.dll", SetLastError = true)]
        internal static extern uint WaitForSingleObject(IntPtr handle, uint milliseconds);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool GetExitCodeProcess(IntPtr process, out uint exitCode);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool CreateDirectoryW(string path, IntPtr securityAttributes);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool CreateHardLinkW(
            string newFileName,
            string existingFileName,
            IntPtr securityAttributes);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        internal static extern IntPtr CreateFileW(
            string fileName,
            uint desiredAccess,
            uint shareMode,
            IntPtr securityAttributes,
            uint creationDisposition,
            uint flagsAndAttributes,
            IntPtr templateFile);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool GetFileInformationByHandle(
            IntPtr file,
            out ByHandleFileInformation information);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        internal static extern uint GetFinalPathNameByHandleW(
            IntPtr file,
            StringBuilder path,
            uint pathLength,
            uint flags);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool SetFileInformationByHandle(
            IntPtr file,
            int informationClass,
            ref FileDispositionInformation information,
            uint bufferSize);

        [DllImport("kernel32.dll", SetLastError = true, EntryPoint = "SetFileInformationByHandle")]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool SetFileInformationByHandleBuffer(
            IntPtr file,
            int informationClass,
            IntPtr information,
            uint bufferSize);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool WriteFile(
            IntPtr file,
            byte[] buffer,
            uint bytesToWrite,
            out uint bytesWritten,
            IntPtr overlapped);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool FlushFileBuffers(IntPtr file);

        internal static IntPtr RtlSecureZeroMemory(IntPtr destination, UIntPtr length)
        {
            ulong count = length.ToUInt64();
            for (ulong offset = 0; offset < count; offset++)
                Marshal.WriteByte(destination, checked((int)offset), 0);
            Thread.MemoryBarrier();
            return destination;
        }

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool CloseHandle(IntPtr handle);

        [DllImport("kernel32.dll")]
        internal static extern IntPtr GetCurrentProcess();

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool DuplicateHandle(
            IntPtr sourceProcess,
            IntPtr sourceHandle,
            IntPtr targetProcess,
            out IntPtr targetHandle,
            uint desiredAccess,
            [MarshalAs(UnmanagedType.Bool)] bool inheritHandle,
            uint options);
    }

    internal sealed class SafeKernelHandle : SafeHandleZeroOrMinusOneIsInvalid
    {
        internal SafeKernelHandle()
            : base(true)
        {
        }

        internal SafeKernelHandle(IntPtr handle)
            : base(true)
        {
            SetHandle(handle);
        }

        protected override bool ReleaseHandle()
        {
            return NativeMethods.CloseHandle(handle);
        }
    }

    public enum FileLinkPolicy
    {
        RequireSingleLink = 0,
        PermitMultipleLinks = 1,
    }

    public sealed class DirectoryIdentity : IDisposable
    {
        private sealed class DirectoryPin
        {
            internal readonly string Path;
            internal readonly string FinalPath;
            internal readonly uint VolumeSerial;
            internal readonly ulong FileIndex;
            internal SafeKernelHandle Handle;

            internal DirectoryPin(string path, SafeKernelHandle handle)
            {
                Path = path;
                Handle = handle;
                NativeMethods.ByHandleFileInformation information = ReadInformation(handle);
                AssertPlainDirectory(information);
                VolumeSerial = information.VolumeSerialNumber;
                FileIndex = ToFileIndex(information);
                FinalPath = ReadFinalPath(handle);
            }
        }

        private readonly object sync = new object();
        private readonly string path;
        private readonly string finalPath;
        private readonly uint volumeSerial;
        private readonly ulong fileIndex;
        private readonly bool deleteAccess;
        private readonly DirectoryIdentity retainedParent;
        private readonly List<DirectoryPin> ancestorPins = new List<DirectoryPin>();
        private SafeKernelHandle handle;
        private bool outsideGitRequired;
        private bool deletePending;
        private bool disposed;

        internal DirectoryIdentity(string exactPath, bool permitExactDeletion)
        {
            path = NormalizeDirectoryPath(exactPath);
            deleteAccess = permitExactDeletion;
            try
            {
                foreach (string ancestor in GetAncestorPaths(path))
                {
                    SafeKernelHandle ancestorHandle = OpenDirectory(ancestor, false);
                    try
                    {
                        ancestorPins.Add(new DirectoryPin(ancestor, ancestorHandle));
                        ancestorHandle = null;
                    }
                    finally
                    {
                        if (ancestorHandle != null)
                            ancestorHandle.Dispose();
                    }
                }

                handle = OpenDirectory(path, deleteAccess);
                NativeMethods.ByHandleFileInformation information = ReadInformation(handle);
                AssertPlainDirectory(information);
                volumeSerial = information.VolumeSerialNumber;
                fileIndex = ToFileIndex(information);
                finalPath = ReadFinalPath(handle);
            }
            catch
            {
                DisposePins();
                if (handle != null)
                {
                    handle.Dispose();
                    handle = null;
                }
                throw;
            }
        }

        internal DirectoryIdentity(DirectoryIdentity exactParent, string exactPath, bool permitExactDeletion)
            : this(exactParent, exactPath, permitExactDeletion, null, true)
        {
        }

        private DirectoryIdentity(
            DirectoryIdentity exactParent,
            string exactPath,
            bool permitExactDeletion,
            SafeKernelHandle existingHandle,
            bool verifyParent)
        {
            if (exactParent == null)
                throw new ArgumentNullException("exactParent");
            retainedParent = exactParent;
            path = NormalizeDirectoryPath(exactPath);
            deleteAccess = permitExactDeletion;
            try
            {
                if (verifyParent)
                    exactParent.Verify();
                handle = existingHandle ?? OpenDirectory(path, deleteAccess);
                NativeMethods.ByHandleFileInformation information = ReadInformation(handle);
                AssertPlainDirectory(information);
                volumeSerial = information.VolumeSerialNumber;
                fileIndex = ToFileIndex(information);
                finalPath = ReadFinalPath(handle);
                if (verifyParent)
                    exactParent.Verify();
            }
            catch
            {
                if (handle != null)
                {
                    if (existingHandle == null)
                        handle.Dispose();
                    handle = null;
                }
                throw;
            }
        }

        public string Path
        {
            get { return path; }
        }

        public void RequireOutsideGit()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (retainedParent != null)
                    retainedParent.RequireOutsideGit();
                AssertOutsideGitLocked();
                outsideGitRequired = true;
            }
        }

        public void Verify()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (deletePending)
                    throw new InvalidOperationException("The exact owned directory is already delete-pending.");

                if (retainedParent != null)
                    retainedParent.Verify();

                foreach (DirectoryPin pin in ancestorPins)
                    VerifyPin(pin);

                NativeMethods.ByHandleFileInformation retained = ReadInformation(handle);
                AssertPlainDirectory(retained);
                using (SafeKernelHandle reopened = OpenDirectory(path, false, deleteAccess))
                {
                    NativeMethods.ByHandleFileInformation current = ReadInformation(reopened);
                    AssertPlainDirectory(current);
                    ulong currentIndex = ToFileIndex(current);
                    string currentFinalPath = ReadFinalPath(reopened);
                    if (retained.VolumeSerialNumber != volumeSerial ||
                        ToFileIndex(retained) != fileIndex ||
                        current.VolumeSerialNumber != volumeSerial || currentIndex != fileIndex ||
                        !String.Equals(currentFinalPath, finalPath, StringComparison.OrdinalIgnoreCase))
                    {
                        throw new InvalidOperationException("A retained directory identity changed.");
                    }
                }
                if (outsideGitRequired)
                    AssertOutsideGitLocked();
            }
        }

        // A bounded manifest pass verifies its root and ancestor chain once. Each
        // retained descendant can then be rebound to its current pathname in O(1)
        // without recursively reverifying every ancestor for every member.
        public void VerifyBoundedMember()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (deletePending)
                    throw new InvalidOperationException("The exact owned directory is already delete-pending.");
                NativeMethods.ByHandleFileInformation retained = ReadInformation(handle);
                AssertPlainDirectory(retained);
                using (SafeKernelHandle reopened = OpenDirectory(path, false, deleteAccess))
                {
                    NativeMethods.ByHandleFileInformation current = ReadInformation(reopened);
                    AssertPlainDirectory(current);
                    if (retained.VolumeSerialNumber != volumeSerial || ToFileIndex(retained) != fileIndex ||
                        current.VolumeSerialNumber != volumeSerial || ToFileIndex(current) != fileIndex ||
                        !String.Equals(ReadFinalPath(reopened), finalPath, StringComparison.OrdinalIgnoreCase))
                    {
                        throw new InvalidOperationException("A retained bounded-pass directory member changed.");
                    }
                }
            }
        }

        public DirectoryIdentity CreateOwnedChildDirectoryExclusive(string leaf)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                VerifyBoundedMember();
                string childPath = ExactChildPath(leaf);
                if (!NativeMethods.CreateDirectoryW(childPath, IntPtr.Zero))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Exclusive child-directory creation failed.");
                SafeKernelHandle retained = null;
                DirectoryIdentity child = null;
                try
                {
                    // Win32 exposes no supported create-directory-and-return-handle primitive.
                    // Keep the unavoidable CreateDirectoryW-to-CreateFileW interval to these
                    // adjacent calls, then accept only the no-follow direct child we retain.
                    retained = OpenDirectory(childPath, true);
                    child = new DirectoryIdentity(this, childPath, true, retained, false);
                    retained = null;
                    if (outsideGitRequired)
                        child.RequireOutsideGit();
                    VerifyBoundedMember();
                    return child;
                }
                catch
                {
                    if (child != null)
                    {
                        try
                        {
                            child.DeleteTreeContents(64, 8);
                            child.DeleteEmptyOwnedDirectory();
                        }
                        finally
                        {
                            child.Dispose();
                        }
                    }
                    else if (retained != null)
                    {
                        try
                        {
                            MarkDeletePending(retained);
                        }
                        finally
                        {
                            retained.Dispose();
                        }
                    }
                    else
                    {
                        throw new InvalidOperationException(
                            "Exclusive directory creation succeeded but its no-follow identity could not be retained; " +
                            "the runner failed closed without path-based cleanup.");
                    }
                    throw;
                }
            }
        }

        public DirectoryIdentity OpenChildDirectoryIdentity(string leaf)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                Verify();
                return new DirectoryIdentity(this, ExactChildPath(leaf), false, null, true);
            }
        }

        public DirectoryIdentity OpenBoundedChildDirectoryIdentity(string leaf)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                return new DirectoryIdentity(this, ExactChildPath(leaf), false, null, false);
            }
        }

        public FileIdentity OpenChildFileIdentity(
            string leaf,
            bool permitExactDeletion,
            FileLinkPolicy linkPolicy)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                Verify();
                return new FileIdentity(
                    this, ExactChildPath(leaf), permitExactDeletion, false, null, false, linkPolicy, true);
            }
        }

        public FileIdentity OpenBoundedChildFileIdentity(
            string leaf,
            bool permitExactDeletion,
            FileLinkPolicy linkPolicy)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                return new FileIdentity(
                    this, ExactChildPath(leaf), permitExactDeletion, false, null, false, linkPolicy, false);
            }
        }

        public OwnedEphemeralFile CreateDeleteOnCloseFileExclusive(string leaf)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                Verify();
                string childPath = ExactChildPath(leaf);
                IntPtr raw = NativeMethods.CreateFileW(
                    childPath,
                    NativeMethods.GENERIC_READ | NativeMethods.GENERIC_WRITE | NativeMethods.DELETE,
                    0,
                    IntPtr.Zero,
                    NativeMethods.CREATE_NEW,
                    NativeMethods.FILE_ATTRIBUTE_NORMAL | NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT |
                        NativeMethods.FILE_FLAG_DELETE_ON_CLOSE,
                    IntPtr.Zero);
                if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Exclusive delete-on-close lock creation failed.");
                return new OwnedEphemeralFile(this, childPath, new SafeKernelHandle(raw));
            }
        }

        public FileIdentity CreateOwnedFileExclusive(string leaf)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                Verify();
                string childPath = ExactChildPath(leaf);
                IntPtr raw = NativeMethods.CreateFileW(
                    childPath,
                    NativeMethods.GENERIC_READ | NativeMethods.GENERIC_WRITE |
                        NativeMethods.FILE_READ_ATTRIBUTES | NativeMethods.DELETE,
                    NativeMethods.FILE_SHARE_READ,
                    IntPtr.Zero,
                    NativeMethods.CREATE_NEW,
                    NativeMethods.FILE_ATTRIBUTE_NORMAL | NativeMethods.FILE_FLAG_WRITE_THROUGH |
                        NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT | NativeMethods.FILE_FLAG_SEQUENTIAL_SCAN,
                    IntPtr.Zero);
                if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Exclusive retained output creation failed.");
                SafeKernelHandle output = new SafeKernelHandle(raw);
                try
                {
                    FileIdentity identity = new FileIdentity(
                        this, childPath, true, false, output, true,
                        FileLinkPolicy.RequireSingleLink, true);
                    output = null;
                    Verify();
                    return identity;
                }
                finally
                {
                    if (output != null)
                    {
                        try
                        {
                            MarkDeletePending(output);
                        }
                        finally
                        {
                            output.Dispose();
                        }
                    }
                }
            }
        }

        public void DeleteTreeContents(int maximumEntries, int maximumDepth)
        {
            if (maximumEntries <= 0 || maximumDepth <= 0)
                throw new ArgumentOutOfRangeException("Owned-tree cleanup bounds must be positive.");
            lock (sync)
            {
                ThrowIfDisposed();
                Verify();
                int count = 0;
                DeleteDirectoryContentsByHandle(path, handle, ref count, 0, maximumEntries, maximumDepth);
                Verify();
            }
        }

        public void DeleteEmptyOwnedDirectory()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (!deleteAccess)
                    throw new InvalidOperationException("This retained directory identity has no deletion authority.");
                if (deletePending)
                    throw new InvalidOperationException("The exact owned directory is already delete-pending.");
                Verify();
                NativeMethods.FileDispositionInformation disposition = new NativeMethods.FileDispositionInformation();
                disposition.DeleteFile = true;
                uint size = checked((uint)Marshal.SizeOf(typeof(NativeMethods.FileDispositionInformation)));
                if (!NativeMethods.SetFileInformationByHandle(
                        handle.DangerousGetHandle(),
                        NativeMethods.FileDispositionInfo,
                        ref disposition,
                        size))
                {
                    throw new Win32Exception(
                        Marshal.GetLastWin32Error(),
                        "The exact retained owned directory could not be marked for deletion.");
                }
                deletePending = true;
            }
        }

        private static SafeKernelHandle OpenDirectory(string directoryPath, bool withDeleteAccess)
        {
            return OpenDirectory(directoryPath, withDeleteAccess, false);
        }

        private static SafeKernelHandle OpenDirectory(
            string directoryPath,
            bool withDeleteAccess,
            bool shareExistingDeleteAccess)
        {
            uint access = NativeMethods.FILE_LIST_DIRECTORY | NativeMethods.FILE_READ_ATTRIBUTES;
            if (withDeleteAccess)
                access |= NativeMethods.DELETE;
            uint share = NativeMethods.FILE_SHARE_READ | NativeMethods.FILE_SHARE_WRITE;
            if (shareExistingDeleteAccess)
                share |= NativeMethods.FILE_SHARE_DELETE;
            IntPtr raw = NativeMethods.CreateFileW(
                directoryPath,
                access,
                share,
                IntPtr.Zero,
                NativeMethods.OPEN_EXISTING,
                NativeMethods.FILE_FLAG_BACKUP_SEMANTICS | NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT,
                IntPtr.Zero);
            if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Opening a retained no-follow directory identity failed.");
            return new SafeKernelHandle(raw);
        }

        private string ExactChildPath(string leaf)
        {
            ValidateLeaf(leaf);
            string childPath = System.IO.Path.GetFullPath(System.IO.Path.Combine(path, leaf));
            if (!String.Equals(System.IO.Path.GetDirectoryName(childPath), path, StringComparison.OrdinalIgnoreCase))
                throw new ArgumentException("A child name escaped its retained directory.", "leaf");
            return childPath;
        }

        internal static void ValidateLeaf(string leaf)
        {
            if (String.IsNullOrEmpty(leaf) || leaf == "." || leaf == ".." || leaf.IndexOf('\0') >= 0 ||
                leaf.IndexOfAny(new char[] {'\\', '/', ':'}) >= 0)
            {
                throw new ArgumentException("An exact direct-child name is required.", "leaf");
            }
        }

        private static List<string> GetAncestorPaths(string exactPath)
        {
            List<string> reversed = new List<string>();
            DirectoryInfo parent = Directory.GetParent(exactPath);
            while (parent != null)
            {
                reversed.Add(parent.FullName);
                DirectoryInfo next = parent.Parent;
                if (next == null || String.Equals(next.FullName, parent.FullName, StringComparison.OrdinalIgnoreCase))
                    break;
                parent = next;
            }
            reversed.Reverse();
            return reversed;
        }

        private static string NormalizeDirectoryPath(string exactPath)
        {
            string fullPath = System.IO.Path.GetFullPath(exactPath);
            string root = System.IO.Path.GetPathRoot(fullPath);
            if (String.Equals(fullPath.TrimEnd('\\', '/'), root.TrimEnd('\\', '/'), StringComparison.OrdinalIgnoreCase))
                return root;
            return fullPath.TrimEnd('\\', '/');
        }

        private static ulong ToFileIndex(NativeMethods.ByHandleFileInformation information)
        {
            return ((ulong)information.FileIndexHigh << 32) | information.FileIndexLow;
        }

        private static void VerifyPin(DirectoryPin pin)
        {
            NativeMethods.ByHandleFileInformation retained = ReadInformation(pin.Handle);
            AssertPlainDirectory(retained);
            using (SafeKernelHandle reopened = OpenDirectory(pin.Path, false))
            {
                NativeMethods.ByHandleFileInformation current = ReadInformation(reopened);
                AssertPlainDirectory(current);
                if (retained.VolumeSerialNumber != pin.VolumeSerial || ToFileIndex(retained) != pin.FileIndex ||
                    current.VolumeSerialNumber != pin.VolumeSerial || ToFileIndex(current) != pin.FileIndex ||
                    !String.Equals(ReadFinalPath(reopened), pin.FinalPath, StringComparison.OrdinalIgnoreCase))
                {
                    throw new InvalidOperationException("A retained ancestor directory identity changed.");
                }
            }
        }

        private void AssertOutsideGitLocked()
        {
            foreach (DirectoryPin pin in ancestorPins)
                AssertNoGitSentinel(pin.Path);
            AssertNoGitSentinel(path);
        }

        private static void AssertNoGitSentinel(string directoryPath)
        {
            string sentinel = System.IO.Path.Combine(directoryPath, ".git");
            if (File.Exists(sentinel) || Directory.Exists(sentinel))
                throw new InvalidOperationException("A retained outside-Git directory chain acquired a .git sentinel.");
        }

        private static void DeleteDirectoryContentsByHandle(
            string directoryPath,
            SafeKernelHandle directoryHandle,
            ref int count,
            int depth,
            int maximumEntries,
            int maximumDepth)
        {
            if (depth > maximumDepth)
                throw new InvalidOperationException("The owned tree exceeded its cleanup depth bound.");
            foreach (string childPath in Directory.EnumerateFileSystemEntries(directoryPath))
            {
                if (++count > maximumEntries)
                    throw new InvalidOperationException("The owned tree exceeded its cleanup entry bound.");
                IntPtr raw = NativeMethods.CreateFileW(
                    childPath,
                    NativeMethods.FILE_READ_ATTRIBUTES | NativeMethods.FILE_LIST_DIRECTORY | NativeMethods.DELETE,
                    NativeMethods.FILE_SHARE_READ | NativeMethods.FILE_SHARE_WRITE,
                    IntPtr.Zero,
                    NativeMethods.OPEN_EXISTING,
                    NativeMethods.FILE_FLAG_BACKUP_SEMANTICS | NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT,
                    IntPtr.Zero);
                if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Opening an owned cleanup entry by no-follow handle failed.");
                using (SafeKernelHandle child = new SafeKernelHandle(raw))
                {
                    NativeMethods.ByHandleFileInformation information = ReadInformation(child);
                    bool isDirectory = (information.FileAttributes & NativeMethods.FILE_ATTRIBUTE_DIRECTORY) != 0;
                    bool isReparse = (information.FileAttributes & NativeMethods.FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                    if (isDirectory && !isReparse)
                    {
                        DeleteDirectoryContentsByHandle(
                            childPath, child, ref count, depth + 1, maximumEntries, maximumDepth);
                    }
                    MarkDeletePending(child);
                }
            }
        }

        internal static void MarkDeletePending(SafeKernelHandle target)
        {
            NativeMethods.FileDispositionInformation disposition = new NativeMethods.FileDispositionInformation();
            disposition.DeleteFile = true;
            uint size = checked((uint)Marshal.SizeOf(typeof(NativeMethods.FileDispositionInformation)));
            if (!NativeMethods.SetFileInformationByHandle(
                    target.DangerousGetHandle(), NativeMethods.FileDispositionInfo, ref disposition, size))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Handle-bound deletion failed.");
            }
        }

        private static NativeMethods.ByHandleFileInformation ReadInformation(SafeKernelHandle directory)
        {
            NativeMethods.ByHandleFileInformation information;
            if (!NativeMethods.GetFileInformationByHandle(directory.DangerousGetHandle(), out information))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Reading a retained directory identity failed.");
            return information;
        }

        private static void AssertPlainDirectory(NativeMethods.ByHandleFileInformation information)
        {
            if ((information.FileAttributes & NativeMethods.FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                (information.FileAttributes & NativeMethods.FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                throw new InvalidOperationException("A retained path is not a plain no-follow directory.");
            }
        }

        private static string ReadFinalPath(SafeKernelHandle directory)
        {
            StringBuilder buffer = new StringBuilder(32768);
            uint length = NativeMethods.GetFinalPathNameByHandleW(
                directory.DangerousGetHandle(), buffer, checked((uint)buffer.Capacity), 0);
            if (length == 0)
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Reading a retained directory final path failed.");
            if (length >= buffer.Capacity)
                throw new InvalidOperationException("A retained directory final path exceeded its bound.");
            return buffer.ToString();
        }

        internal static string ReadAnyFinalPath(SafeKernelHandle target)
        {
            return ReadFinalPath(target);
        }

        private void ThrowIfDisposed()
        {
            if (disposed)
                throw new ObjectDisposedException("DirectoryIdentity");
        }

        public void Dispose()
        {
            lock (sync)
            {
                if (disposed)
                    return;
                if (handle != null)
                {
                    handle.Dispose();
                    handle = null;
                }
                DisposePins();
                disposed = true;
            }
            GC.SuppressFinalize(this);
        }

        private void DisposePins()
        {
            for (int index = ancestorPins.Count - 1; index >= 0; index--)
            {
                if (ancestorPins[index].Handle != null)
                {
                    ancestorPins[index].Handle.Dispose();
                    ancestorPins[index].Handle = null;
                }
            }
            ancestorPins.Clear();
        }
    }

    public sealed class OwnedEphemeralFile : IDisposable
    {
        private DirectoryIdentity parent;
        private readonly string path;
        private SafeKernelHandle handle;
        private bool disposed;

        internal OwnedEphemeralFile(DirectoryIdentity exactParent, string exactPath, SafeKernelHandle exactHandle)
        {
            parent = exactParent;
            path = exactPath;
            handle = exactHandle;
        }

        public string Path
        {
            get { return path; }
        }

        public void Dispose()
        {
            if (disposed)
                return;
            if (handle != null)
            {
                handle.Dispose();
                handle = null;
            }
            parent = null;
            disposed = true;
            GC.SuppressFinalize(this);
        }
    }

    public sealed class FileIdentity : IDisposable
    {
        private readonly object sync = new object();
        private DirectoryIdentity parent;
        private readonly bool ownsParent;
        private readonly string path;
        private readonly string finalPath;
        private readonly uint volumeSerial;
        private readonly ulong fileIndex;
        private readonly bool deleteAccess;
        private readonly bool inheritedWritable;
        private readonly FileLinkPolicy linkPolicy;
        private readonly uint numberOfLinks;
        private SafeKernelHandle handle;
        private string cachedSha256;
        private bool inheritedLeaseIssued;
        private bool inheritedWriteSealed;
        private bool deletePending;
        private bool disposed;

        internal FileIdentity(
            DirectoryIdentity exactParent,
            string exactPath,
            bool permitExactDeletion,
            bool takeParentOwnership,
            SafeKernelHandle existingHandle,
            bool permitInheritedWrite,
            FileLinkPolicy requiredLinkPolicy,
            bool verifyParent)
        {
            parent = exactParent;
            ownsParent = takeParentOwnership;
            path = System.IO.Path.GetFullPath(exactPath);
            deleteAccess = permitExactDeletion;
            inheritedWritable = permitInheritedWrite;
            linkPolicy = requiredLinkPolicy;
            try
            {
                handle = existingHandle ?? OpenFileRetained(path, permitExactDeletion);
                NativeMethods.ByHandleFileInformation information = ReadInformation(handle);
                AssertPlainFile(information, linkPolicy);
                if (inheritedWritable && ToFileSize(information) != 0)
                    throw new InvalidOperationException("A retained inherited output did not begin empty.");
                volumeSerial = information.VolumeSerialNumber;
                fileIndex = ToFileIndex(information);
                numberOfLinks = information.NumberOfLinks;
                finalPath = DirectoryIdentity.ReadAnyFinalPath(handle);
                if (verifyParent)
                    Verify();
                else
                    VerifyBoundedMember();
            }
            catch
            {
                if (handle != null)
                {
                    if (existingHandle == null)
                        handle.Dispose();
                    handle = null;
                }
                throw;
            }
        }

        public string Path
        {
            get { return path; }
        }

        public void RequireOutsideGit()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                parent.RequireOutsideGit();
            }
        }

        public void Verify()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (deletePending)
                    throw new InvalidOperationException("The exact retained file is already delete-pending.");
                parent.Verify();
                NativeMethods.ByHandleFileInformation retained = ReadInformation(handle);
                AssertPlainFile(retained, linkPolicy);
                using (SafeKernelHandle reopened = OpenFileForIdentityVerification(path))
                {
                    NativeMethods.ByHandleFileInformation current = ReadInformation(reopened);
                    AssertPlainFile(current, linkPolicy);
                    if (retained.VolumeSerialNumber != volumeSerial || ToFileIndex(retained) != fileIndex ||
                        current.VolumeSerialNumber != volumeSerial || ToFileIndex(current) != fileIndex ||
                        retained.NumberOfLinks != numberOfLinks || current.NumberOfLinks != numberOfLinks ||
                        !String.Equals(DirectoryIdentity.ReadAnyFinalPath(reopened), finalPath, StringComparison.OrdinalIgnoreCase))
                    {
                        throw new InvalidOperationException("A retained file identity changed.");
                    }
                }
                parent.Verify();
            }
        }

        public void VerifyBoundedMember()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (deletePending)
                    throw new InvalidOperationException("The exact retained file is already delete-pending.");
                NativeMethods.ByHandleFileInformation retained = ReadInformation(handle);
                AssertPlainFile(retained, linkPolicy);
                using (SafeKernelHandle reopened = OpenFileForIdentityVerification(path))
                {
                    NativeMethods.ByHandleFileInformation current = ReadInformation(reopened);
                    AssertPlainFile(current, linkPolicy);
                    if (retained.VolumeSerialNumber != volumeSerial || ToFileIndex(retained) != fileIndex ||
                        current.VolumeSerialNumber != volumeSerial || ToFileIndex(current) != fileIndex ||
                        retained.NumberOfLinks != numberOfLinks || current.NumberOfLinks != numberOfLinks ||
                        !String.Equals(DirectoryIdentity.ReadAnyFinalPath(reopened), finalPath, StringComparison.OrdinalIgnoreCase))
                    {
                        throw new InvalidOperationException("A retained bounded-pass file member changed.");
                    }
                }
            }
        }

        public string GetSha256()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (inheritedWritable && !inheritedWriteSealed)
                    throw new InvalidOperationException("An inherited output must be sealed before hashing.");
                Verify();
                if (cachedSha256 != null)
                    return cachedSha256;
                using (SafeFileHandle borrowed = new SafeFileHandle(handle.DangerousGetHandle(), false))
                using (FileStream stream = new FileStream(borrowed, FileAccess.Read, 64 * 1024, false))
                using (SHA256 sha256 = SHA256.Create())
                {
                    stream.Position = 0;
                    byte[] digest = sha256.ComputeHash(stream);
                    cachedSha256 = BitConverter.ToString(digest).Replace("-", String.Empty);
                    Array.Clear(digest, 0, digest.Length);
                    return cachedSha256;
                }
            }
        }

        public long GetLength()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                Verify();
                return checked((long)ToFileSize(ReadInformation(handle)));
            }
        }

        public long GetBoundedMemberLength()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                NativeMethods.ByHandleFileInformation information = ReadInformation(handle);
                AssertPlainFile(information, linkPolicy);
                if (information.NumberOfLinks != numberOfLinks)
                    throw new InvalidOperationException("A retained bounded-pass file link count changed.");
                return checked((long)ToFileSize(information));
            }
        }

        public string GetBoundedMemberSha256()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (inheritedWritable && !inheritedWriteSealed)
                    throw new InvalidOperationException("An inherited output must be sealed before hashing.");
                VerifyBoundedMember();
                if (cachedSha256 != null)
                    return cachedSha256;
                using (SafeFileHandle borrowed = new SafeFileHandle(handle.DangerousGetHandle(), false))
                using (FileStream stream = new FileStream(borrowed, FileAccess.Read, 64 * 1024, false))
                using (SHA256 sha256 = SHA256.Create())
                {
                    stream.Position = 0;
                    byte[] digest = sha256.ComputeHash(stream);
                    cachedSha256 = BitConverter.ToString(digest).Replace("-", String.Empty);
                    Array.Clear(digest, 0, digest.Length);
                    return cachedSha256;
                }
            }
        }

        internal SafeKernelHandle DuplicateInheritableForChild()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (!inheritedWritable || inheritedLeaseIssued || inheritedWriteSealed || cachedSha256 != null)
                    throw new InvalidOperationException("The retained output does not permit another inherited writer.");
                Verify();
                IntPtr duplicate;
                IntPtr process = NativeMethods.GetCurrentProcess();
                if (!NativeMethods.DuplicateHandle(
                        process,
                        handle.DangerousGetHandle(),
                        process,
                        out duplicate,
                        NativeMethods.GENERIC_WRITE | NativeMethods.FILE_READ_ATTRIBUTES,
                        true,
                        0))
                {
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Duplicating an explicit inherited output handle failed.");
                }
                inheritedLeaseIssued = true;
                return new SafeKernelHandle(duplicate);
            }
        }

        internal SafeKernelHandle DuplicateInheritableReadForChild()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (inheritedWritable && !inheritedWriteSealed)
                    throw new InvalidOperationException("An inherited output must be sealed before it can be shared for reading.");
                Verify();
                IntPtr duplicate;
                IntPtr process = NativeMethods.GetCurrentProcess();
                if (!NativeMethods.DuplicateHandle(
                        process,
                        handle.DangerousGetHandle(),
                        process,
                        out duplicate,
                        NativeMethods.GENERIC_READ | NativeMethods.FILE_READ_ATTRIBUTES,
                        true,
                        0))
                {
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Duplicating an explicit inherited input handle failed.");
                }
                return new SafeKernelHandle(duplicate);
            }
        }

        public void SealInheritedWrite(long maximumBytes)
        {
            if (maximumBytes <= 0)
                throw new ArgumentOutOfRangeException("maximumBytes");
            lock (sync)
            {
                ThrowIfDisposed();
                if (!inheritedWritable || !inheritedLeaseIssued || inheritedWriteSealed)
                    throw new InvalidOperationException("The retained output has no completed inherited write to seal.");
                Verify();
                long length = checked((long)ToFileSize(ReadInformation(handle)));
                if (length <= 0 || length > maximumBytes)
                    throw new InvalidOperationException("The inherited output is empty or exceeds its byte bound.");
                inheritedWriteSealed = true;
                GetSha256();
                Verify();
            }
        }

        public byte[] ReadBoundedBytes(int maximumBytes)
        {
            if (maximumBytes <= 0)
                throw new ArgumentOutOfRangeException("maximumBytes");
            lock (sync)
            {
                ThrowIfDisposed();
                if (inheritedWritable && !inheritedWriteSealed)
                    throw new InvalidOperationException("An inherited output must be sealed before reading.");
                Verify();
                long length = checked((long)ToFileSize(ReadInformation(handle)));
                if (length <= 0 || length > maximumBytes)
                    throw new InvalidOperationException("The retained file is empty or exceeds its byte bound.");
                byte[] bytes = new byte[checked((int)length)];
                using (SafeFileHandle borrowed = new SafeFileHandle(handle.DangerousGetHandle(), false))
                using (FileStream stream = new FileStream(borrowed, FileAccess.Read, 64 * 1024, false))
                {
                    stream.Position = 0;
                    int offset = 0;
                    while (offset < bytes.Length)
                    {
                        int read = stream.Read(bytes, offset, bytes.Length - offset);
                        if (read <= 0)
                            throw new EndOfStreamException("The retained file was truncated during its bounded read.");
                        offset += read;
                    }
                    if (stream.ReadByte() != -1)
                        throw new InvalidOperationException("The retained file grew during its bounded read.");
                }
                Verify();
                return bytes;
            }
        }

        public FileIdentity CopyExclusiveTo(DirectoryIdentity destination, string leaf)
        {
            lock (sync)
            {
                ThrowIfDisposed();
                VerifyBoundedMember();
                destination.VerifyBoundedMember();
                DirectoryIdentity.ValidateLeaf(leaf);
                string targetPath = System.IO.Path.GetFullPath(System.IO.Path.Combine(destination.Path, leaf));
                if (!String.Equals(System.IO.Path.GetDirectoryName(targetPath), destination.Path, StringComparison.OrdinalIgnoreCase))
                    throw new ArgumentException("A copy target escaped its retained directory.", "leaf");

                IntPtr raw = NativeMethods.CreateFileW(
                    targetPath,
                    NativeMethods.GENERIC_READ | NativeMethods.GENERIC_WRITE |
                        NativeMethods.FILE_READ_ATTRIBUTES | NativeMethods.DELETE,
                    0,
                    IntPtr.Zero,
                    NativeMethods.CREATE_NEW,
                    NativeMethods.FILE_ATTRIBUTE_NORMAL | NativeMethods.FILE_FLAG_WRITE_THROUGH |
                        NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT,
                    IntPtr.Zero);
                if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Creating an exclusive retained copy failed.");
                SafeKernelHandle target = new SafeKernelHandle(raw);
                FileIdentity result = null;
                try
                {
                    using (SafeFileHandle borrowedSource = new SafeFileHandle(handle.DangerousGetHandle(), false))
                    using (SafeFileHandle borrowedTarget = new SafeFileHandle(target.DangerousGetHandle(), false))
                    using (FileStream source = new FileStream(borrowedSource, FileAccess.Read, 64 * 1024, false))
                    using (FileStream output = new FileStream(borrowedTarget, FileAccess.Write, 64 * 1024, false))
                    {
                        source.Position = 0;
                        source.CopyTo(output, 64 * 1024);
                        output.Flush();
                    }
                    if (!NativeMethods.FlushFileBuffers(target.DangerousGetHandle()))
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Flushing an exclusive retained copy failed.");
                    // PCSX2 must reopen config copies by pathname. Close the exclusive
                    // construction handle only after the bytes are durable, then retain
                    // the reopened read identity and recheck its digest. The exact owned
                    // directory remains pinned throughout and owns failure cleanup.
                    target.Dispose();
                    target = null;
                    result = new FileIdentity(
                        destination, targetPath, false, false, null, false,
                        FileLinkPolicy.RequireSingleLink, false);
                    if (result.GetBoundedMemberSha256() != GetBoundedMemberSha256())
                        throw new InvalidOperationException("A retained config copy changed during its read-only handoff.");
                    VerifyBoundedMember();
                    destination.VerifyBoundedMember();
                    FileIdentity completed = result;
                    result = null;
                    return completed;
                }
                catch
                {
                    try
                    {
                        if (target != null)
                            DirectoryIdentity.MarkDeletePending(target);
                    }
                    finally
                    {
                        if (result != null)
                            result.Dispose();
                        if (target != null)
                            target.Dispose();
                    }
                    throw;
                }
            }
        }

        public void DeleteExact()
        {
            lock (sync)
            {
                ThrowIfDisposed();
                if (!deleteAccess)
                    throw new InvalidOperationException("This retained file identity has no deletion authority.");
                Verify();
                DirectoryIdentity.MarkDeletePending(handle);
                deletePending = true;
            }
        }

        private static SafeKernelHandle OpenFileRetained(string filePath, bool withDeleteAccess)
        {
            uint access = NativeMethods.GENERIC_READ | NativeMethods.FILE_READ_ATTRIBUTES;
            if (withDeleteAccess)
                access |= NativeMethods.DELETE;
            uint share = NativeMethods.FILE_SHARE_READ;
            IntPtr raw = NativeMethods.CreateFileW(
                filePath,
                access,
                share,
                IntPtr.Zero,
                NativeMethods.OPEN_EXISTING,
                NativeMethods.FILE_ATTRIBUTE_NORMAL | NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT |
                    NativeMethods.FILE_FLAG_SEQUENTIAL_SCAN,
                IntPtr.Zero);
            if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Opening a retained no-follow file identity failed.");
            return new SafeKernelHandle(raw);
        }

        private static SafeKernelHandle OpenFileForIdentityVerification(string filePath)
        {
            IntPtr raw = NativeMethods.CreateFileW(
                filePath,
                NativeMethods.FILE_READ_ATTRIBUTES,
                NativeMethods.FILE_SHARE_READ | NativeMethods.FILE_SHARE_WRITE | NativeMethods.FILE_SHARE_DELETE,
                IntPtr.Zero,
                NativeMethods.OPEN_EXISTING,
                NativeMethods.FILE_ATTRIBUTE_NORMAL | NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT,
                IntPtr.Zero);
            if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Opening a path-only file identity verifier failed.");
            return new SafeKernelHandle(raw);
        }

        private static NativeMethods.ByHandleFileInformation ReadInformation(SafeKernelHandle file)
        {
            NativeMethods.ByHandleFileInformation information;
            if (!NativeMethods.GetFileInformationByHandle(file.DangerousGetHandle(), out information))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Reading a retained file identity failed.");
            return information;
        }

        private static ulong ToFileIndex(NativeMethods.ByHandleFileInformation information)
        {
            return ((ulong)information.FileIndexHigh << 32) | information.FileIndexLow;
        }

        private static ulong ToFileSize(NativeMethods.ByHandleFileInformation information)
        {
            return ((ulong)information.FileSizeHigh << 32) | information.FileSizeLow;
        }

        private static void AssertPlainFile(
            NativeMethods.ByHandleFileInformation information,
            FileLinkPolicy requiredLinkPolicy)
        {
            if ((information.FileAttributes & NativeMethods.FILE_ATTRIBUTE_DIRECTORY) != 0 ||
                (information.FileAttributes & NativeMethods.FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                throw new InvalidOperationException("A retained path is not a plain no-follow file.");
            }
            if (information.NumberOfLinks == 0 ||
                (requiredLinkPolicy == FileLinkPolicy.RequireSingleLink && information.NumberOfLinks != 1))
            {
                throw new InvalidOperationException("A retained file violates its explicit hard-link policy.");
            }
        }

        private void ThrowIfDisposed()
        {
            if (disposed)
                throw new ObjectDisposedException("FileIdentity");
        }

        public void Dispose()
        {
            lock (sync)
            {
                if (disposed)
                    return;
                if (handle != null)
                {
                    handle.Dispose();
                    handle = null;
                }
                if (ownsParent && parent != null)
                    parent.Dispose();
                parent = null;
                disposed = true;
            }
            GC.SuppressFinalize(this);
        }
    }

    public sealed class OwnedJobProcess : IDisposable
    {
        private readonly object sync = new object();
        private SafeKernelHandle job;
        private SafeKernelHandle process;
        private bool processCreated;
        private bool startAttempted;
        private bool ownershipClosed;
        private bool disposed;

        internal OwnedJobProcess(SafeKernelHandle configuredJob)
        {
            job = configuredJob;
        }

        public void Start(
            string executablePath,
            string[] arguments,
            string workingDirectory,
            IDictionary<string, string> environment)
        {
            Start(executablePath, arguments, workingDirectory, environment, new Hashtable());
        }

        public void Start(
            string executablePath,
            string[] arguments,
            string workingDirectory,
            IDictionary<string, string> environment,
            IDictionary inheritedFiles)
        {
            if (String.IsNullOrEmpty(executablePath))
                throw new ArgumentException("An executable path is required.", "executablePath");
            if (arguments == null)
                throw new ArgumentNullException("arguments");
            if (String.IsNullOrEmpty(workingDirectory))
                throw new ArgumentException("A working directory is required.", "workingDirectory");
            if (environment == null)
                throw new ArgumentNullException("environment");
            if (inheritedFiles == null)
                throw new ArgumentNullException("inheritedFiles");

            lock (sync)
            {
                ThrowIfDisposed();
                if (startAttempted)
                    throw new InvalidOperationException("This owner permits exactly one process start attempt.");
                startAttempted = true;

                IntPtr attributeList = IntPtr.Zero;
                IntPtr jobList = IntPtr.Zero;
                IntPtr handleList = IntPtr.Zero;
                IntPtr environmentBlock = IntPtr.Zero;
                int environmentBytes = 0;
                StringBuilder commandLine = BuildCommandLine(executablePath, arguments);
                List<SafeKernelHandle> inheritedHandles = new List<SafeKernelHandle>();
                Dictionary<string, string> launchEnvironment =
                    new Dictionary<string, string>(environment, StringComparer.OrdinalIgnoreCase);
                try
                {
                    List<DictionaryEntry> requestedHandles = new List<DictionaryEntry>();
                    foreach (DictionaryEntry entry in inheritedFiles)
                    {
                        string name = entry.Key as string;
                        FileIdentity identity = entry.Value as FileIdentity;
                        bool outputName = name == "OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE" ||
                            name == "OMEGA_FRONTEND_ASSEMBLY_OUTPUT_HANDLE" ||
                            name == "OMEGA_FRONTEND_SELFTEST_OUTPUT_HANDLE";
                        bool inputName = name != null && Regex.IsMatch(
                            name,
                            @"^OMEGA_FRONTEND_INPUT_HANDLE_(0[0-9]|1[0-5])$",
                            RegexOptions.CultureInvariant);
                        if ((!outputName && !inputName) || identity == null)
                        {
                            throw new ArgumentException("An inherited output mapping is not in the closed allowlist.", "inheritedFiles");
                        }
                        if (launchEnvironment.ContainsKey(name))
                            throw new ArgumentException("An inherited output mapping collides with the fixed environment.", "inheritedFiles");
                        requestedHandles.Add(entry);
                    }
                    requestedHandles.Sort(delegate(DictionaryEntry left, DictionaryEntry right)
                    {
                        return StringComparer.Ordinal.Compare((string)left.Key, (string)right.Key);
                    });
                    foreach (DictionaryEntry entry in requestedHandles)
                    {
                        FileIdentity identity = (FileIdentity)entry.Value;
                        string name = (string)entry.Key;
                        SafeKernelHandle duplicate = name.StartsWith(
                            "OMEGA_FRONTEND_INPUT_HANDLE_", StringComparison.Ordinal)
                            ? identity.DuplicateInheritableReadForChild()
                            : identity.DuplicateInheritableForChild();
                        inheritedHandles.Add(duplicate);
                        launchEnvironment.Add(
                            (string)entry.Key,
                            duplicate.DangerousGetHandle().ToInt64().ToString(CultureInfo.InvariantCulture));
                    }

                    IntPtr attributeBytes = IntPtr.Zero;
                    int attributeCount = inheritedHandles.Count == 0 ? 1 : 2;
                    NativeMethods.InitializeProcThreadAttributeList(IntPtr.Zero, attributeCount, 0, ref attributeBytes);
                    if (attributeBytes == IntPtr.Zero || Marshal.GetLastWin32Error() != NativeMethods.ERROR_INSUFFICIENT_BUFFER)
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Sizing the process attribute list failed.");
                    attributeList = Marshal.AllocHGlobal(attributeBytes);
                    if (!NativeMethods.InitializeProcThreadAttributeList(attributeList, attributeCount, 0, ref attributeBytes))
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Initializing the process attribute list failed.");

                    jobList = Marshal.AllocHGlobal(IntPtr.Size);
                    Marshal.WriteIntPtr(jobList, job.DangerousGetHandle());
                    if (!NativeMethods.UpdateProcThreadAttribute(
                            attributeList,
                            0,
                            NativeMethods.PROC_THREAD_ATTRIBUTE_JOB_LIST,
                            jobList,
                            new IntPtr(IntPtr.Size),
                            IntPtr.Zero,
                            IntPtr.Zero))
                    {
                        throw new Win32Exception(
                            Marshal.GetLastWin32Error(),
                            "Installing atomic process Job Object ownership failed.");
                    }

                    if (inheritedHandles.Count != 0)
                    {
                        handleList = Marshal.AllocHGlobal(checked(inheritedHandles.Count * IntPtr.Size));
                        for (int index = 0; index < inheritedHandles.Count; index++)
                        {
                            Marshal.WriteIntPtr(
                                handleList,
                                checked(index * IntPtr.Size),
                                inheritedHandles[index].DangerousGetHandle());
                        }
                        if (!NativeMethods.UpdateProcThreadAttribute(
                                attributeList,
                                0,
                                NativeMethods.PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                handleList,
                                new IntPtr(checked(inheritedHandles.Count * IntPtr.Size)),
                                IntPtr.Zero,
                                IntPtr.Zero))
                        {
                            throw new Win32Exception(
                                Marshal.GetLastWin32Error(),
                                "Installing the explicit inherited output handle list failed.");
                        }
                    }

                    environmentBlock = BuildEnvironmentBlock(launchEnvironment, out environmentBytes);
                    NativeMethods.StartupInfoEx startupInfo = new NativeMethods.StartupInfoEx();
                    startupInfo.StartupInfo.cb = Marshal.SizeOf(typeof(NativeMethods.StartupInfoEx));
                    startupInfo.lpAttributeList = attributeList;
                    NativeMethods.ProcessInformation processInformation;
                    if (!NativeMethods.CreateProcessW(
                            executablePath,
                            commandLine,
                            IntPtr.Zero,
                            IntPtr.Zero,
                            inheritedHandles.Count != 0,
                            NativeMethods.CREATE_SUSPENDED | NativeMethods.CREATE_UNICODE_ENVIRONMENT |
                                NativeMethods.EXTENDED_STARTUPINFO_PRESENT,
                            environmentBlock,
                            workingDirectory,
                            ref startupInfo,
                            out processInformation))
                    {
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateProcessW failed.");
                    }

                    // PROC_THREAD_ATTRIBUTE_JOB_LIST makes membership part of process creation.
                    // There is no runnable or suspended process outside the owner job.
                    process = new SafeKernelHandle(processInformation.hProcess);
                    processCreated = true;
                    using (SafeKernelHandle thread = new SafeKernelHandle(processInformation.hThread))
                    {
                        if (NativeMethods.ResumeThread(thread.DangerousGetHandle()) == NativeMethods.RESUME_FAILED)
                            throw new Win32Exception(Marshal.GetLastWin32Error(), "The atomically job-owned process could not be resumed.");
                    }
                }
                finally
                {
                    for (int index = 0; index < commandLine.Length; index++)
                        commandLine[index] = '\0';
                    if (environmentBlock != IntPtr.Zero)
                    {
                        NativeMethods.RtlSecureZeroMemory(environmentBlock, new UIntPtr(checked((uint)environmentBytes)));
                        Marshal.FreeHGlobal(environmentBlock);
                    }
                    if (jobList != IntPtr.Zero)
                    {
                        NativeMethods.RtlSecureZeroMemory(jobList, new UIntPtr(checked((uint)IntPtr.Size)));
                        Marshal.FreeHGlobal(jobList);
                    }
                    if (handleList != IntPtr.Zero)
                    {
                        NativeMethods.RtlSecureZeroMemory(
                            handleList,
                            new UIntPtr(checked((uint)(inheritedHandles.Count * IntPtr.Size))));
                        Marshal.FreeHGlobal(handleList);
                    }
                    for (int index = inheritedHandles.Count - 1; index >= 0; index--)
                        inheritedHandles[index].Dispose();
                    launchEnvironment.Clear();
                    if (attributeList != IntPtr.Zero)
                    {
                        NativeMethods.DeleteProcThreadAttributeList(attributeList);
                        Marshal.FreeHGlobal(attributeList);
                    }
                }
            }
        }

        public int WaitForExit(int timeoutMilliseconds)
        {
            if (timeoutMilliseconds <= 0)
                throw new ArgumentOutOfRangeException("timeoutMilliseconds");

            lock (sync)
            {
                ThrowIfDisposed();
                if (!processCreated || process == null || process.IsInvalid)
                    throw new InvalidOperationException("No process was created.");

                uint waitResult = NativeMethods.WaitForSingleObject(
                    process.DangerousGetHandle(), checked((uint)timeoutMilliseconds));
                if (waitResult == NativeMethods.WAIT_TIMEOUT)
                    throw new TimeoutException("The job-owned process exceeded its bounded wait.");
                if (waitResult == NativeMethods.WAIT_FAILED)
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Waiting for the job-owned process failed.");
                if (waitResult != NativeMethods.WAIT_OBJECT_0)
                    throw new InvalidOperationException("Waiting for the job-owned process returned an unexpected status.");

                uint exitCode;
                if (!NativeMethods.GetExitCodeProcess(process.DangerousGetHandle(), out exitCode))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "The completed process exit code was unavailable.");
                if (exitCode == NativeMethods.STILL_ACTIVE)
                    throw new InvalidOperationException("The signaled process still reported an active exit code.");
                return unchecked((int)exitCode);
            }
        }

        public void TerminateOwnership(int terminationTimeoutMilliseconds)
        {
            if (terminationTimeoutMilliseconds <= 0)
                throw new ArgumentOutOfRangeException("terminationTimeoutMilliseconds");

            lock (sync)
            {
                ThrowIfDisposed();
                if (ownershipClosed)
                    return;

                Stopwatch deadline = Stopwatch.StartNew();
                Exception jobProofFailure = null;
                try
                {
                    if (job != null)
                    {
                        if (processCreated && !NativeMethods.TerminateJobObject(job.DangerousGetHandle(), 0xC000013A))
                            throw new Win32Exception(Marshal.GetLastWin32Error(), "Terminating the owned Job Object failed.");

                        while (true)
                        {
                            NativeMethods.JobObjectBasicAccountingInformation accounting;
                            uint returned;
                            uint size = checked((uint)Marshal.SizeOf(typeof(NativeMethods.JobObjectBasicAccountingInformation)));
                            if (!NativeMethods.QueryInformationJobObject(
                                    job.DangerousGetHandle(),
                                    NativeMethods.JobObjectBasicAccountingInformationClass,
                                    out accounting,
                                    size,
                                    out returned))
                            {
                                throw new Win32Exception(
                                    Marshal.GetLastWin32Error(),
                                    "Querying Job Object accounting information failed.");
                            }
                            if (returned < size)
                                throw new InvalidOperationException("Job Object accounting information was truncated.");
                            if (accounting.ActiveProcesses == 0)
                                break;
                            if (deadline.ElapsedMilliseconds >= terminationTimeoutMilliseconds)
                                throw new TimeoutException("The Job Object retained active processes beyond its bound.");
                            Thread.Sleep(10);
                        }
                    }
                }
                catch (Exception error)
                {
                    jobProofFailure = error;
                }

                Exception rootProofFailure = null;
                if (processCreated && process != null && !process.IsInvalid)
                {
                    try
                    {
                        long remaining = terminationTimeoutMilliseconds - deadline.ElapsedMilliseconds;
                        if (remaining <= 0)
                            throw new TimeoutException("The root-process termination proof exceeded its shared bound.");
                        uint waitResult = NativeMethods.WaitForSingleObject(
                            process.DangerousGetHandle(), checked((uint)remaining));
                        if (waitResult == NativeMethods.WAIT_TIMEOUT)
                            throw new TimeoutException("Job termination did not produce bounded root-process termination.");
                        if (waitResult == NativeMethods.WAIT_FAILED)
                            throw new Win32Exception(Marshal.GetLastWin32Error(), "Confirming root-process termination failed.");
                        if (waitResult != NativeMethods.WAIT_OBJECT_0)
                            throw new InvalidOperationException("Process-tree termination returned an unexpected status.");
                    }
                    catch (Exception error)
                    {
                        rootProofFailure = error;
                    }
                }

                if (job != null)
                {
                    job.Dispose();
                    job = null;
                }
                if (jobProofFailure != null || rootProofFailure != null)
                {
                    Exception cause = jobProofFailure ?? rootProofFailure;
                    throw new InvalidOperationException("Bounded process-tree termination could not be proven.", cause);
                }
                ownershipClosed = true;
            }
        }

        private static IntPtr BuildEnvironmentBlock(IDictionary<string, string> environment, out int byteCount)
        {
            List<KeyValuePair<string, string>> entries = new List<KeyValuePair<string, string>>(environment);
            entries.Sort(delegate(KeyValuePair<string, string> left, KeyValuePair<string, string> right)
            {
                return StringComparer.OrdinalIgnoreCase.Compare(left.Key, right.Key);
            });

            StringBuilder block = new StringBuilder();
            foreach (KeyValuePair<string, string> entry in entries)
            {
                if (String.IsNullOrEmpty(entry.Key) || entry.Key.IndexOf('=') >= 0 || entry.Key.IndexOf('\0') >= 0 ||
                    entry.Value == null || entry.Value.IndexOf('\0') >= 0)
                {
                    throw new ArgumentException("A child environment entry is invalid.", "environment");
                }
                block.Append(entry.Key);
                block.Append('=');
                block.Append(entry.Value);
                block.Append('\0');
            }
            if (entries.Count == 0)
                block.Append('\0');
            block.Append('\0');
            char[] characters = new char[block.Length];
            block.CopyTo(0, characters, 0, characters.Length);
            byteCount = checked(characters.Length * sizeof(char));
            IntPtr result = Marshal.AllocHGlobal(byteCount);
            try
            {
                Marshal.Copy(characters, 0, result, characters.Length);
                return result;
            }
            catch
            {
                NativeMethods.RtlSecureZeroMemory(result, new UIntPtr(checked((uint)byteCount)));
                Marshal.FreeHGlobal(result);
                throw;
            }
            finally
            {
                Array.Clear(characters, 0, characters.Length);
                for (int index = 0; index < block.Length; index++)
                    block[index] = '\0';
            }
        }

        private void ThrowIfDisposed()
        {
            if (disposed)
                throw new ObjectDisposedException("OwnedJobProcess");
        }

        public void Dispose()
        {
            lock (sync)
            {
                if (disposed)
                    return;
                if (job != null)
                {
                    job.Dispose();
                    job = null;
                }
                if (process != null)
                {
                    process.Dispose();
                    process = null;
                }
                disposed = true;
            }
            GC.SuppressFinalize(this);
        }

        private static StringBuilder BuildCommandLine(string executablePath, string[] arguments)
        {
            StringBuilder commandLine = new StringBuilder();
            AppendQuotedArgument(commandLine, executablePath);
            foreach (string argument in arguments)
            {
                if (argument == null)
                    throw new ArgumentException("Process arguments must not contain null values.", "arguments");
                commandLine.Append(' ');
                AppendQuotedArgument(commandLine, argument);
            }
            return commandLine;
        }

        private static void AppendQuotedArgument(StringBuilder target, string argument)
        {
            if (argument.IndexOf('\0') >= 0)
                throw new ArgumentException("Process arguments must not contain NUL characters.");
            if (argument.Length != 0 && argument.IndexOfAny(new char[] {' ', '\t', '\n', '\v', '"'}) < 0)
            {
                target.Append(argument);
                return;
            }

            target.Append('"');
            int backslashes = 0;
            foreach (char character in argument)
            {
                if (character == '\\')
                {
                    backslashes++;
                    continue;
                }
                if (character == '"')
                {
                    target.Append('\\', backslashes * 2 + 1);
                    target.Append('"');
                    backslashes = 0;
                    continue;
                }
                target.Append('\\', backslashes);
                backslashes = 0;
                target.Append(character);
            }
            target.Append('\\', backslashes * 2);
            target.Append('"');
        }
    }

    public static class JobProcessLauncher
    {
        public static OwnedJobProcess Create()
        {
            IntPtr rawJob = NativeMethods.CreateJobObjectW(IntPtr.Zero, null);
            if (rawJob == IntPtr.Zero || rawJob == new IntPtr(-1))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateJobObjectW failed.");

            SafeKernelHandle job = new SafeKernelHandle(rawJob);
            try
            {
                NativeMethods.JobObjectExtendedLimitInformation limits = new NativeMethods.JobObjectExtendedLimitInformation();
                limits.BasicLimitInformation.LimitFlags = NativeMethods.JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                uint size = checked((uint)Marshal.SizeOf(typeof(NativeMethods.JobObjectExtendedLimitInformation)));
                if (!NativeMethods.SetInformationJobObject(
                        job.DangerousGetHandle(),
                        NativeMethods.JobObjectExtendedLimitInformationClass,
                        ref limits,
                        size))
                {
                    throw new Win32Exception(
                        Marshal.GetLastWin32Error(),
                        "The Job Object could not be configured for kill-on-close ownership.");
                }
                OwnedJobProcess owner = new OwnedJobProcess(job);
                job = null;
                return owner;
            }
            finally
            {
                if (job != null)
                    job.Dispose();
            }
        }

        public static DirectoryIdentity OpenDirectoryIdentity(string path)
        {
            if (String.IsNullOrEmpty(path))
                throw new ArgumentException("A directory path is required.", "path");
            return new DirectoryIdentity(path, false);
        }

        public static FileIdentity OpenFileIdentity(string path, FileLinkPolicy linkPolicy)
        {
            if (String.IsNullOrEmpty(path))
                throw new ArgumentException("A file path is required.", "path");
            string fullPath = Path.GetFullPath(path);
            string parentPath = Path.GetDirectoryName(fullPath);
            if (String.IsNullOrEmpty(parentPath))
                throw new ArgumentException("A file path must have a parent directory.", "path");
            DirectoryIdentity parent = new DirectoryIdentity(parentPath, false);
            try
            {
                FileIdentity identity = new FileIdentity(
                    parent, fullPath, false, true, null, false, linkPolicy, true);
                parent = null;
                return identity;
            }
            finally
            {
                if (parent != null)
                    parent.Dispose();
            }
        }

        public static void CleanupPublishTemporaries(DirectoryIdentity parent, string finalLeaf)
        {
            if (parent == null)
                throw new ArgumentNullException("parent");
            DirectoryIdentity.ValidateLeaf(finalLeaf);
            Regex pattern = new Regex(
                "^" + Regex.Escape(finalLeaf) + @"\.[0-9a-fA-F]{32}\.publish\.tmp$",
                RegexOptions.CultureInvariant);
            parent.Verify();
            int removed = 0;
            int enumerated = 0;
            foreach (string entry in Directory.EnumerateFileSystemEntries(parent.Path))
            {
                if (++enumerated > 4096)
                    throw new InvalidOperationException("The publication parent exceeded its enumeration bound.");
                string leaf = Path.GetFileName(entry);
                if (!pattern.IsMatch(leaf))
                    continue;
                if (++removed > 64)
                    throw new InvalidOperationException("Too many stale publication temporaries were present.");
                using (FileIdentity temporary = parent.OpenChildFileIdentity(
                    leaf, true, FileLinkPolicy.RequireSingleLink))
                    temporary.DeleteExact();
            }
            parent.Verify();
            enumerated = 0;
            foreach (string entry in Directory.EnumerateFileSystemEntries(parent.Path))
            {
                if (++enumerated > 4096)
                    throw new InvalidOperationException("The publication parent exceeded its verification bound.");
                if (pattern.IsMatch(Path.GetFileName(entry)))
                    throw new InvalidOperationException("A stale publication temporary survived exact handle-bound cleanup.");
            }
        }

        public static void PublishExclusive(
            DirectoryIdentity parent,
            string finalLeaf,
            byte[] bytes,
            ref bool publicationSucceeded)
        {
            if (parent == null)
                throw new ArgumentNullException("parent");
            DirectoryIdentity.ValidateLeaf(finalLeaf);
            if (bytes == null || bytes.Length == 0 || bytes.Length > 4 * 1024 * 1024)
                throw new ArgumentException("The public report bytes are empty or exceed their bound.", "bytes");
            if (publicationSucceeded)
                throw new InvalidOperationException("The caller already recorded a completed publication.");

            parent.Verify();
            string temporaryLeaf = finalLeaf + "." + Guid.NewGuid().ToString("N") + ".publish.tmp";
            string temporaryPath = Path.Combine(parent.Path, temporaryLeaf);
            SafeKernelHandle file = null;
            bool renamed = false;
            Exception failure = null;
            try
            {
                IntPtr raw = NativeMethods.CreateFileW(
                    temporaryPath,
                    NativeMethods.GENERIC_WRITE | NativeMethods.FILE_READ_ATTRIBUTES | NativeMethods.DELETE,
                    0,
                    IntPtr.Zero,
                    NativeMethods.CREATE_NEW,
                    NativeMethods.FILE_ATTRIBUTE_NORMAL | NativeMethods.FILE_FLAG_WRITE_THROUGH |
                        NativeMethods.FILE_FLAG_OPEN_REPARSE_POINT,
                    IntPtr.Zero);
                if (raw == IntPtr.Zero || raw == new IntPtr(-1))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Creating the exclusive public temporary failed.");
                file = new SafeKernelHandle(raw);
                NativeMethods.ByHandleFileInformation temporaryInformation;
                if (!NativeMethods.GetFileInformationByHandle(file.DangerousGetHandle(), out temporaryInformation) ||
                    (temporaryInformation.FileAttributes &
                        (NativeMethods.FILE_ATTRIBUTE_DIRECTORY | NativeMethods.FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
                    temporaryInformation.NumberOfLinks != 1 || temporaryInformation.FileSizeHigh != 0 ||
                    temporaryInformation.FileSizeLow != 0)
                {
                    throw new InvalidOperationException(
                        "The exclusive public temporary was not an empty, single-link, plain file.");
                }

                uint offset = 0;
                while (offset < bytes.Length)
                {
                    byte[] chunk;
                    int remaining = bytes.Length - checked((int)offset);
                    if (offset == 0)
                    {
                        chunk = bytes;
                    }
                    else
                    {
                        chunk = new byte[remaining];
                        Buffer.BlockCopy(bytes, checked((int)offset), chunk, 0, remaining);
                    }
                    uint written;
                    if (!NativeMethods.WriteFile(
                            file.DangerousGetHandle(), chunk, checked((uint)remaining), out written, IntPtr.Zero) ||
                        written != remaining)
                    {
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Writing the public temporary failed.");
                    }
                    offset += written;
                }
                if (!NativeMethods.FlushFileBuffers(file.DangerousGetHandle()))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Flushing the public temporary failed.");

                if (!NativeMethods.GetFileInformationByHandle(file.DangerousGetHandle(), out temporaryInformation) ||
                    (temporaryInformation.FileAttributes &
                        (NativeMethods.FILE_ATTRIBUTE_DIRECTORY | NativeMethods.FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
                    temporaryInformation.NumberOfLinks != 1 ||
                    (((ulong)temporaryInformation.FileSizeHigh << 32) | temporaryInformation.FileSizeLow) !=
                        checked((ulong)bytes.Length))
                {
                    throw new InvalidOperationException(
                        "The flushed public temporary changed identity, link count, kind, or length.");
                }
                parent.Verify();

                string fullFinalPath = Path.Combine(parent.Path, finalLeaf);
                byte[] finalNameBytes = Encoding.Unicode.GetBytes(fullFinalPath);
                int rootOffset = IntPtr.Size == 8 ? 8 : 4;
                int lengthOffset = rootOffset + IntPtr.Size;
                int nameOffset = lengthOffset + sizeof(uint);
                int renameBytes = checked(nameOffset + finalNameBytes.Length + sizeof(char));
                IntPtr rename = Marshal.AllocHGlobal(renameBytes);
                try
                {
                    for (int index = 0; index < renameBytes; index++)
                        Marshal.WriteByte(rename, index, 0);
                    Marshal.WriteByte(rename, 0, 0); // ReplaceIfExists = FALSE.
                    Marshal.WriteIntPtr(rename, rootOffset, IntPtr.Zero);
                    Marshal.WriteInt32(rename, lengthOffset, finalNameBytes.Length);
                    Marshal.Copy(finalNameBytes, 0, new IntPtr(rename.ToInt64() + nameOffset), finalNameBytes.Length);
                    if (!NativeMethods.SetFileInformationByHandleBuffer(
                            file.DangerousGetHandle(), NativeMethods.FileRenameInfo, rename, checked((uint)renameBytes)))
                    {
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Same-handle exclusive public publication failed.");
                    }
                    // This replacement-disabled rename is the final fallible action.
                    // Nothing after it may turn a successfully published report into
                    // an apparent failure or delete it during error recovery.
                    renamed = true;
                    publicationSucceeded = true;
                }
                finally
                {
                    try
                    {
                        NativeMethods.RtlSecureZeroMemory(rename, new UIntPtr(checked((uint)renameBytes)));
                        Marshal.FreeHGlobal(rename);
                        Array.Clear(finalNameBytes, 0, finalNameBytes.Length);
                    }
                    catch
                    {
                        if (!renamed)
                            throw;
                        // Post-publication cleanup is deliberately nonthrowing.
                    }
                }
            }
            catch (Exception error)
            {
                failure = error;
            }
            finally
            {
                if (file != null && !renamed)
                {
                    try
                    {
                        DirectoryIdentity.MarkDeletePending(file);
                    }
                    catch (Exception cleanupError)
                    {
                        failure = new InvalidOperationException(
                            "Publication failed and its exact GUID temporary could not be deleted by handle.",
                            failure == null ? cleanupError : new AggregateException(failure, cleanupError));
                    }
                }
                if (file != null)
                {
                    try
                    {
                        file.Dispose();
                    }
                    catch
                    {
                        if (!renamed)
                            throw;
                        // Safe-handle release cannot invalidate the completed rename.
                    }
                }
            }
            if (!renamed && failure != null)
                throw failure;
        }

        public static void SelfTest()
        {
            using (OwnedJobProcess owner = Create())
            {
                owner.TerminateOwnership(1000);
            }
            RunFilesystemSelfTest();
        }

        private static void RunFilesystemSelfTest()
        {
            DirectoryIdentity owned = null;
            FileIdentity report = null;
            FileIdentity retainedOutput = null;
            FileIdentity environmentOutput = null;
            FileStream cleanupBlocker = null;
            Exception failure = null;
            byte[] reportBytes = new byte[] {123, 125, 10};
            using (DirectoryIdentity temporaryRoot = OpenDirectoryIdentity(Path.GetTempPath()))
            {
                try
                {
                    string leaf = ".omega-frontend-helper-selftest-" + Guid.NewGuid().ToString("N");
                    owned = temporaryRoot.CreateOwnedChildDirectoryExclusive(leaf);
                    string staleLeaf = "report.json." + Guid.NewGuid().ToString("N") + ".publish.tmp";
                    File.WriteAllBytes(Path.Combine(owned.Path, staleLeaf), new byte[] {0xA5});
                    CleanupPublishTemporaries(owned, "report.json");
                    bool reportPublished = false;
                    PublishExclusive(owned, "report.json", reportBytes, ref reportPublished);
                    if (!reportPublished)
                        throw new InvalidOperationException("The synthetic report publication did not commit its status.");
                    report = owned.OpenChildFileIdentity(
                        "report.json", true, FileLinkPolicy.RequireSingleLink);
                    if (report.GetSha256().Length != 64)
                        throw new InvalidOperationException("The synthetic published identity has no SHA-256 digest.");
                    bool noClobberRejected = false;
                    bool duplicatePublished = false;
                    try
                    {
                        PublishExclusive(owned, "report.json", new byte[] {0x00}, ref duplicatePublished);
                    }
                    catch
                    {
                        noClobberRejected = true;
                    }
                    if (!noClobberRejected || duplicatePublished)
                        throw new InvalidOperationException("The synthetic no-clobber publication was accepted.");
                    CleanupPublishTemporaries(owned, "report.json");
                    report.Verify();
                    report.DeleteExact();
                    report.Dispose();
                    report = null;

                    retainedOutput = owned.CreateOwnedFileExclusive("retained-output.bin");
                    bool pathWriteRejected = false;
                    try
                    {
                        using (FileStream ignored = new FileStream(
                            retainedOutput.Path,
                            FileMode.Open,
                            FileAccess.Write,
                            FileShare.ReadWrite | FileShare.Delete))
                        {
                        }
                    }
                    catch (IOException)
                    {
                        pathWriteRejected = true;
                    }
                    catch (UnauthorizedAccessException)
                    {
                        pathWriteRejected = true;
                    }
                    if (!pathWriteRejected)
                        throw new InvalidOperationException("A retained output admitted a path-based substitute writer.");

                    byte[] inheritedBytes = new byte[] {0xA5, 0x5A};
                    using (SafeKernelHandle inherited = retainedOutput.DuplicateInheritableForChild())
                    {
                        uint written;
                        if (!NativeMethods.WriteFile(
                                inherited.DangerousGetHandle(),
                                inheritedBytes,
                                checked((uint)inheritedBytes.Length),
                                out written,
                                IntPtr.Zero) || written != inheritedBytes.Length ||
                            !NativeMethods.FlushFileBuffers(inherited.DangerousGetHandle()))
                        {
                            throw new Win32Exception(Marshal.GetLastWin32Error(), "The inherited-output self-test write failed.");
                        }
                    }
                    retainedOutput.SealInheritedWrite(16);
                    byte[] retainedBytes = retainedOutput.ReadBoundedBytes(16);
                    if (retainedBytes.Length != inheritedBytes.Length ||
                        retainedBytes[0] != inheritedBytes[0] || retainedBytes[1] != inheritedBytes[1] ||
                        retainedOutput.GetSha256() != retainedOutput.GetSha256())
                    {
                        throw new InvalidOperationException("The retained output changed after its inherited write was sealed.");
                    }
                    Array.Clear(retainedBytes, 0, retainedBytes.Length);
                    Array.Clear(inheritedBytes, 0, inheritedBytes.Length);
                    retainedOutput.DeleteExact();
                    retainedOutput.Dispose();
                    retainedOutput = null;

                    environmentOutput = owned.CreateOwnedFileExclusive("environment-output.bin");
                    RunProcessEnvironmentSelfTest(owned, environmentOutput);
                    environmentOutput.DeleteExact();
                    environmentOutput.Dispose();
                    environmentOutput = null;

                    string hardLinkSource = Path.Combine(owned.Path, "hard-link-source.bin");
                    string hardLinkAlias = Path.Combine(owned.Path, "hard-link-alias.bin");
                    File.WriteAllBytes(hardLinkSource, new byte[] {0x11});
                    if (!NativeMethods.CreateHardLinkW(hardLinkAlias, hardLinkSource, IntPtr.Zero))
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "The hard-link rejection self-test could not create its fixture.");
                    bool hardLinkRejected = false;
                    try
                    {
                        using (FileIdentity ignored = owned.OpenChildFileIdentity(
                            "hard-link-source.bin", false, FileLinkPolicy.RequireSingleLink))
                        {
                        }
                    }
                    catch (InvalidOperationException)
                    {
                        hardLinkRejected = true;
                    }
                    if (!hardLinkRejected)
                        throw new InvalidOperationException("A strict retained input accepted a multiple-link file.");

                    string blockerPath = Path.Combine(owned.Path, "cleanup-blocker.bin");
                    cleanupBlocker = new FileStream(
                        blockerPath, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.Read);
                    bool cleanupFailureSurfaced = false;
                    try
                    {
                        owned.DeleteTreeContents(32, 4);
                    }
                    catch (IOException)
                    {
                        cleanupFailureSurfaced = true;
                    }
                    catch (UnauthorizedAccessException)
                    {
                        cleanupFailureSurfaced = true;
                    }
                    catch (Win32Exception)
                    {
                        cleanupFailureSurfaced = true;
                    }
                    if (!cleanupFailureSurfaced)
                        throw new InvalidOperationException("Exact cleanup silently bypassed a nondeletable retained child.");
                    cleanupBlocker.Dispose();
                    cleanupBlocker = null;

                    string preexistingLeaf = "preexisting-directory";
                    Directory.CreateDirectory(Path.Combine(owned.Path, preexistingLeaf));
                    bool preexistingDirectoryRejected = false;
                    try
                    {
                        using (DirectoryIdentity ignored = owned.CreateOwnedChildDirectoryExclusive(preexistingLeaf))
                        {
                        }
                    }
                    catch (Win32Exception)
                    {
                        preexistingDirectoryRejected = true;
                    }
                    if (!preexistingDirectoryRejected)
                        throw new InvalidOperationException("Exclusive directory creation adopted a preexisting child.");
                }
                catch (Exception error)
                {
                    failure = error;
                }
                finally
                {
                    Array.Clear(reportBytes, 0, reportBytes.Length);
                    if (cleanupBlocker != null)
                        cleanupBlocker.Dispose();
                    if (retainedOutput != null)
                    {
                        try
                        {
                            retainedOutput.DeleteExact();
                        }
                        catch (Exception cleanupError)
                        {
                            failure = new InvalidOperationException(
                                "The inherited-output self-test file could not be deleted exactly.",
                                failure == null ? cleanupError : new AggregateException(failure, cleanupError));
                        }
                        retainedOutput.Dispose();
                    }
                    if (environmentOutput != null)
                    {
                        try
                        {
                            environmentOutput.DeleteExact();
                        }
                        catch (Exception cleanupError)
                        {
                            failure = new InvalidOperationException(
                                "The child-environment self-test output could not be deleted exactly.",
                                failure == null ? cleanupError : new AggregateException(failure, cleanupError));
                        }
                        environmentOutput.Dispose();
                    }
                    if (report != null)
                    {
                        try
                        {
                            report.DeleteExact();
                        }
                        catch (Exception cleanupError)
                        {
                            failure = new InvalidOperationException(
                                "The helper self-test report could not be deleted exactly.",
                                failure == null ? cleanupError : new AggregateException(failure, cleanupError));
                        }
                        report.Dispose();
                    }
                    if (owned != null)
                    {
                        try
                        {
                            owned.DeleteTreeContents(32, 4);
                            owned.DeleteEmptyOwnedDirectory();
                        }
                        catch (Exception cleanupError)
                        {
                            failure = new InvalidOperationException(
                                "The helper self-test directory could not be deleted exactly.",
                                failure == null ? cleanupError : new AggregateException(failure, cleanupError));
                        }
                        owned.Dispose();
                    }
                }
            }
            if (failure != null)
                throw failure;
        }

        private static void RunProcessEnvironmentSelfTest(
            DirectoryIdentity workingDirectory,
            FileIdentity retainedOutput)
        {
            const string outputName = "OMEGA_FRONTEND_SELFTEST_OUTPUT_HANDLE";
            Dictionary<string, string> environment =
                new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            string[] retainedNames = new string[]
            {
                "SystemRoot", "WINDIR", "ComSpec", "TEMP", "TMP", "PSModulePath", "PATHEXT"
            };
            foreach (string name in retainedNames)
            {
                string value = Environment.GetEnvironmentVariable(name, EnvironmentVariableTarget.Process);
                if (!String.IsNullOrEmpty(value))
                    environment.Add(name, value);
            }
            environment.Add("OMEGA_SELFTEST_MARKER", Guid.NewGuid().ToString("N"));

            string systemRoot;
            if (!environment.TryGetValue("SystemRoot", out systemRoot))
                throw new InvalidOperationException("The process environment self-test requires SystemRoot.");
            string powershell = Path.Combine(
                systemRoot, "System32", "WindowsPowerShell", "v1.0", "powershell.exe");
            if (!File.Exists(powershell))
                throw new InvalidOperationException("The process environment self-test requires Windows PowerShell.");

            string script =
                "$names=@([Environment]::GetEnvironmentVariables([EnvironmentVariableTarget]::Process).Keys|" +
                "ForEach-Object{[string]$_}|Sort-Object);" +
                "$builder=New-Object Text.StringBuilder;" +
                "foreach($name in $names){" +
                "$value=[Environment]::GetEnvironmentVariable($name,[EnvironmentVariableTarget]::Process);" +
                "$encoded=[Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($value));" +
                "[void]$builder.Append($name).Append('=').Append($encoded).Append([char]10)};" +
                "$raw=[Int64]::Parse($env:" + outputName + ",[Globalization.CultureInfo]::InvariantCulture);" +
                "$safe=[Microsoft.Win32.SafeHandles.SafeFileHandle]::new([IntPtr]$raw,$true);" +
                "$stream=[IO.FileStream]::new($safe,[IO.FileAccess]::Write);" +
                "$bytes=[Text.Encoding]::UTF8.GetBytes($builder.ToString());" +
                "$stream.Write($bytes,0,$bytes.Length);$stream.Flush();$stream.Dispose()";

            Hashtable inherited = new Hashtable();
            inherited.Add(outputName, retainedOutput);
            Exception failure = null;
            int exitCode = -1;
            using (OwnedJobProcess owner = Create())
            {
                try
                {
                    owner.Start(
                        powershell,
                        new string[] {"-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script},
                        workingDirectory.Path,
                        environment,
                        inherited);
                    exitCode = owner.WaitForExit(30000);
                }
                catch (Exception error)
                {
                    failure = error;
                }
                finally
                {
                    try
                    {
                        owner.TerminateOwnership(5000);
                    }
                    catch (Exception terminationError)
                    {
                        failure = failure == null ? terminationError :
                            new AggregateException(failure, terminationError);
                    }
                }
            }
            if (failure != null)
                throw new InvalidOperationException("The job-owned environment-reporting child failed.", failure);
            if (exitCode != 0)
                throw new InvalidOperationException("The job-owned environment-reporting child returned a nonzero status.");

            retainedOutput.SealInheritedWrite(64 * 1024);
            byte[] report = retainedOutput.ReadBoundedBytes(64 * 1024);
            try
            {
                string text = new UTF8Encoding(false, true).GetString(report);
                Dictionary<string, string> observed =
                    new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
                foreach (string line in text.Split(new char[] {'\n'}, StringSplitOptions.RemoveEmptyEntries))
                {
                    int separator = line.IndexOf('=');
                    if (separator <= 0 || separator == line.Length - 1)
                        throw new InvalidOperationException("The environment-reporting child emitted a malformed row.");
                    string name = line.Substring(0, separator);
                    string value = new UTF8Encoding(false, true).GetString(
                        Convert.FromBase64String(line.Substring(separator + 1)));
                    if (observed.ContainsKey(name))
                        throw new InvalidOperationException("The environment-reporting child emitted a duplicate name.");
                    observed.Add(name, value);
                }
                if (observed.Count != environment.Count + 1)
                {
                    List<string> unexpected = new List<string>();
                    foreach (string name in observed.Keys)
                    {
                        if (!environment.ContainsKey(name) && name != outputName)
                            unexpected.Add(name);
                    }
                    List<string> missing = new List<string>();
                    foreach (string name in environment.Keys)
                    {
                        if (!observed.ContainsKey(name))
                            missing.Add(name);
                    }
                    throw new InvalidOperationException(
                        "The job-owned child received an inexact environment; unexpected names: " +
                        String.Join(",", unexpected.ToArray()) + "; missing names: " +
                        String.Join(",", missing.ToArray()) + ".");
                }
                foreach (KeyValuePair<string, string> expected in environment)
                {
                    string actual;
                    if (!observed.TryGetValue(expected.Key, out actual) || actual != expected.Value)
                        throw new InvalidOperationException("The job-owned child environment changed a retained entry.");
                }
                string inheritedValue;
                if (!observed.TryGetValue(outputName, out inheritedValue) || inheritedValue.Length == 0 ||
                    inheritedValue[0] == '0' || !Regex.IsMatch(inheritedValue, @"^[0-9]+$", RegexOptions.CultureInvariant))
                {
                    throw new InvalidOperationException("The child did not report its sole explicit inherited output handle.");
                }
            }
            finally
            {
                Array.Clear(report, 0, report.Length);
                environment.Clear();
            }
        }
    }
}
