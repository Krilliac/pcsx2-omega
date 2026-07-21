// SPDX-License-Identifier: GPL-3.0+

#include "OmegaVumReadTrace.h"

#include "Config.h"
#include "DebugTools/Breakpoints.h"
#include "Host.h"
#include "Memory.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/FileSystem.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#endif

namespace OmegaVumReadTrace
{
namespace
{
constexpr u32 VUM_PRIMARY_END_OFFSET = 88U;
constexpr u32 VUM_MINIMUM_BYTES = 112U;
constexpr u32 RETAIL_EE_RAM_BYTES = Ps2MemSize::MainRam;
constexpr size_t MAX_SELECTED_COPIES = 64U;
constexpr size_t MAX_CRC_CANDIDATES = 64U;
constexpr u64 MAX_CRC_BYTES = 2ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr size_t MAX_LOAD_SITES = 65536U;
constexpr size_t MAX_REPORT_LIST_ITEMS = 262144U;
constexpr size_t MAX_SITE_OFFSET_MEMBERSHIPS = 1048576U;
constexpr size_t MAX_REPORT_BYTES = 16U * 1024U * 1024U;
constexpr u64 MAX_TRACE_FRAMES = 10000U;

static_assert(MAX_SELECTED_COPIES <= MAX_CRC_CANDIDATES);
static_assert(MAX_LOAD_SITES <= MAX_REPORT_LIST_ITEMS);
static_assert(RETAIL_EE_RAM_BYTES == 32U * 1024U * 1024U);

constexpr bool CanInspectCrcCandidate(
	const size_t candidate_count, const u64 inspected_bytes, const u32 candidate_bytes)
{
	return candidate_count < MAX_CRC_CANDIDATES && inspected_bytes <= MAX_CRC_BYTES &&
		candidate_bytes <= MAX_CRC_BYTES - inspected_bytes;
}

static_assert(CanInspectCrcCandidate(0, 0, VUM_MINIMUM_BYTES));
static_assert(CanInspectCrcCandidate(
	MAX_CRC_CANDIDATES - 1U, MAX_CRC_BYTES - VUM_MINIMUM_BYTES, VUM_MINIMUM_BYTES));
static_assert(!CanInspectCrcCandidate(MAX_CRC_CANDIDATES, 0, VUM_MINIMUM_BYTES));
static_assert(!CanInspectCrcCandidate(0, MAX_CRC_BYTES, VUM_MINIMUM_BYTES));

constexpr bool CanAppendReportBytes(const size_t current_bytes, const size_t fragment_bytes)
{
	return current_bytes <= MAX_REPORT_BYTES && fragment_bytes <= MAX_REPORT_BYTES - current_bytes;
}

static_assert(CanAppendReportBytes(0, MAX_REPORT_BYTES));
static_assert(CanAppendReportBytes(MAX_REPORT_BYTES, 0));
static_assert(!CanAppendReportBytes(MAX_REPORT_BYTES, 1));

enum class Phase
{
	Disabled,
	Configured,
	LoadingSavestate,
	Prepared,
	Armed,
	Stopping,
	Failed,
	Finalized,
};

struct Span
{
	u32 base = 0;
	u32 size = 0;
};

struct ReadKey
{
	u32 relative_offset = 0;
	u32 width = 0;

	bool operator<(const ReadKey& rhs) const
	{
		return std::tie(relative_offset, width) < std::tie(rhs.relative_offset, rhs.width);
	}
};

struct VifKey
{
	u32 source_relative_offset = 0;
	u32 source_word_count = 0;
	u32 remaining_output_element_count_before_chunk = 0;

	bool operator<(const VifKey& rhs) const
	{
		return std::tie(source_relative_offset, source_word_count, remaining_output_element_count_before_chunk) <
			std::tie(rhs.source_relative_offset, rhs.source_word_count,
				rhs.remaining_output_element_count_before_chunk);
	}
};

struct SiteState
{
	u32 width = 0;
	u64 execution_count = 0;
	std::set<u32> relative_offsets;
};

struct State
{
	Phase phase = Phase::Disabled;
	std::string output_path;
	u32 expected_disc_crc = 0;
	u32 expected_primary_extent = 0;
	u32 expected_crc32 = 0;
	u64 maximum_frames = 0;
	u64 quiet_frames = 0;
	u64 frame_count = 0;
	u64 last_event_frame = 0;
	bool has_event = false;
	bool output_ready = false;
	size_t site_offset_membership_count = 0;
	std::string stop_reason = "vm_shutdown";
	std::string failure_reason;
	std::vector<Span> spans;
	std::map<u64, u32> site_tokens;
	std::vector<SiteState> sites;
	std::map<ReadKey, u64> reads;
	std::map<VifKey, u64> vif_events;
};

std::mutex s_mutex;
State s_state;
std::atomic_bool s_armed{false};
std::atomic_bool s_shutdown_requested{false};

const char* GetEnv(const char* name)
{
	const char* value = std::getenv(name);
	return (value && value[0] != '\0') ? value : nullptr;
}

std::string TemporaryOutputPathLocked()
{
	return s_state.output_path + ".tmp";
}

struct FileIdentity
{
	u64 volume_serial = 0;
	std::array<u8, 16> file_id = {};
	bool valid = false;
};

struct ExclusivePublishResult
{
	bool published = false;
	bool cleanup_confirmed = true;
};

#ifdef _WIN32
constexpr bool IsSafeWindowsLeaf(const std::wstring_view leaf)
{
	if (leaf.empty() || leaf == L"." || leaf == L".." || leaf.back() == L'.' ||
		leaf.back() == L' ')
		return false;
	for (const wchar_t character : leaf)
	{
		if (character == L'\\' || character == L'/' || character == L':' || character == L'\0')
			return false;
	}
	return true;
}

static_assert(IsSafeWindowsLeaf(L"trace.json"));
static_assert(!IsSafeWindowsLeaf(L""));
static_assert(!IsSafeWindowsLeaf(L".."));
static_assert(!IsSafeWindowsLeaf(L"trace:stream"));
static_assert(!IsSafeWindowsLeaf(L"subdir/trace.json"));

bool ReadFileIdentity(const HANDLE file, FileIdentity* identity)
{
	FILE_ID_INFO information = {};
	if (!GetFileInformationByHandleEx(file, FileIdInfo, &information, sizeof(information)))
		return false;

	identity->volume_serial = information.VolumeSerialNumber;
	for (size_t index = 0; index < identity->file_id.size(); index++)
		identity->file_id[index] = information.FileId.Identifier[index];
	identity->valid = true;
	return true;
}

bool SameFileIdentity(const FileIdentity& lhs, const FileIdentity& rhs)
{
	return lhs.valid && rhs.valid && lhs.volume_serial == rhs.volume_serial &&
		lhs.file_id == rhs.file_id;
}

bool MarkDeleteOnClose(const HANDLE file)
{
	FILE_DISPOSITION_INFO disposition = {};
	disposition.DeleteFile = TRUE;
	return SetFileInformationByHandle(
		file, FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
}

struct WindowsOutputTarget
{
	std::wstring parent_path;
	std::wstring final_leaf;
	std::wstring temporary_path;
};

bool ParseWindowsOutputTarget(const std::string& path, WindowsOutputTarget* target)
{
	const std::wstring wpath = FileSystem::GetWin32Path(path);
	if (wpath.empty() || wpath.find(L'\0') != std::wstring::npos)
		return false;

	const size_t separator = wpath.find_last_of(L"\\/");
	if (separator == std::wstring::npos)
	{
		target->parent_path = L".";
		target->final_leaf = wpath;
	}
	else
	{
		target->final_leaf = wpath.substr(separator + 1U);
		if (separator == 0)
			target->parent_path = wpath.substr(0, 1U);
		else if (separator == 2U && wpath[1] == L':')
			target->parent_path = wpath.substr(0, 3U);
		else
			target->parent_path = wpath.substr(0, separator);
	}

	if (!IsSafeWindowsLeaf(target->final_leaf) ||
		target->final_leaf.size() > std::numeric_limits<DWORD>::max() / sizeof(wchar_t))
		return false;
	target->temporary_path = wpath + L".tmp";
	return true;
}

HANDLE OpenValidatedParentNoLog(const std::wstring& path, FileIdentity* identity)
{
	const HANDLE parent = CreateFileW(path.c_str(),
		FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
		FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (parent == INVALID_HANDLE_VALUE)
		return INVALID_HANDLE_VALUE;

	FILE_ATTRIBUTE_TAG_INFO attributes = {};
	if (!GetFileInformationByHandleEx(parent, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
		(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
		(attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
		!ReadFileIdentity(parent, identity))
	{
		CloseHandle(parent);
		return INVALID_HANDLE_VALUE;
	}
	return parent;
}

bool RenameOpenFileNoReplaceNoLog(
	const HANDLE file, const HANDLE parent, const std::wstring_view final_leaf)
{
	const size_t name_bytes = final_leaf.size() * sizeof(wchar_t);
	if (name_bytes > std::numeric_limits<DWORD>::max() - sizeof(FILE_RENAME_INFO))
		return false;

	const size_t information_bytes = sizeof(FILE_RENAME_INFO) + name_bytes;
	const size_t storage_units = information_bytes / sizeof(std::max_align_t) +
		((information_bytes % sizeof(std::max_align_t)) != 0 ? 1U : 0U);
	std::vector<std::max_align_t> storage(storage_units);
	std::memset(storage.data(), 0, information_bytes);
	FILE_RENAME_INFO* information = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
	information->ReplaceIfExists = FALSE;
	information->RootDirectory = parent;
	information->FileNameLength = static_cast<DWORD>(name_bytes);
	std::memcpy(information->FileName, final_leaf.data(), name_bytes);
	return SetFileInformationByHandle(
		file, FileRenameInfo, information, static_cast<DWORD>(information_bytes)) != FALSE;
}

ExclusivePublishResult PublishExclusiveNoLog(
	const std::string& path, const std::string& contents)
{
	WindowsOutputTarget target;
	if (!ParseWindowsOutputTarget(path, &target))
		return {};

	FileIdentity parent_identity;
	const HANDLE parent = OpenValidatedParentNoLog(target.parent_path, &parent_identity);
	if (parent == INVALID_HANDLE_VALUE)
		return {};

	const HANDLE file = CreateFileW(target.temporary_path.c_str(),
		GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0, nullptr, CREATE_NEW,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (file == INVALID_HANDLE_VALUE)
	{
		CloseHandle(parent);
		return {false, true};
	}

	FileIdentity created_identity;
	FILE_ATTRIBUTE_TAG_INFO created_attributes = {};
	bool complete = ReadFileIdentity(file, &created_identity) &&
		GetFileInformationByHandleEx(file, FileAttributeTagInfo, &created_attributes,
			sizeof(created_attributes)) != FALSE &&
		(created_attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;

	FileIdentity revalidated_parent_identity;
	const HANDLE revalidated_parent = OpenValidatedParentNoLog(
		target.parent_path, &revalidated_parent_identity);
	complete = complete && revalidated_parent != INVALID_HANDLE_VALUE &&
		SameFileIdentity(parent_identity, revalidated_parent_identity);
	if (revalidated_parent != INVALID_HANDLE_VALUE)
		complete = (CloseHandle(revalidated_parent) != FALSE) && complete;

	size_t offset = 0;
	while (complete && offset < contents.size())
	{
		const size_t remaining = contents.size() - offset;
		const DWORD chunk = static_cast<DWORD>(
			std::min<size_t>(remaining, std::numeric_limits<DWORD>::max()));
		DWORD written = 0;
		complete = WriteFile(file, contents.data() + offset, chunk, &written, nullptr) != FALSE &&
			written == chunk;
		offset += complete ? written : 0;
	}
	complete = complete && FlushFileBuffers(file) != FALSE;
	const bool renamed = complete && RenameOpenFileNoReplaceNoLog(file, parent, target.final_leaf);
	const bool committed = renamed && FlushFileBuffers(file) != FALSE;

	if (committed)
	{
		// The exact open file has been renamed and flushed under the validated
		// parent.  CloseHandle bookkeeping cannot undo that committed publication.
		CloseHandle(file);
		CloseHandle(parent);
		return {true, true};
	}

	// Before a rename, this removes only the exact temporary file we created.
	// After a rename whose final flush failed, a successful delete-on-close and
	// close are the only conditions under which we may claim the final leaf was
	// rolled back.  Otherwise the final leaf can still exist and publication must
	// be reported truthfully.
	const bool marked_for_deletion = MarkDeleteOnClose(file);
	const bool file_closed = CloseHandle(file) != FALSE;
	CloseHandle(parent);
	if (renamed && !(marked_for_deletion && file_closed))
		return {true, false};
	return {false, marked_for_deletion && file_closed};
}
#else
ExclusivePublishResult PublishExclusiveNoLog(const std::string&, const std::string&)
{
	return {};
}
#endif

bool ParseU32(const char* text, const int base, u32* value)
{
	if (!text)
		return false;

	u32 parsed = 0;
	const char* end = text + std::strlen(text);
	const auto result = std::from_chars(text, end, parsed, base);
	if (result.ec != std::errc() || result.ptr != end)
		return false;

	*value = parsed;
	return true;
}

bool ParseU64(const char* text, u64* value)
{
	if (!text)
		return false;

	u64 parsed = 0;
	const char* end = text + std::strlen(text);
	const auto result = std::from_chars(text, end, parsed, 10);
	if (result.ec != std::errc() || result.ptr != end)
		return false;

	*value = parsed;
	return true;
}

u32 ReadU32(const u8* bytes)
{
	return static_cast<u32>(bytes[0]) | (static_cast<u32>(bytes[1]) << 8) |
		(static_cast<u32>(bytes[2]) << 16) | (static_cast<u32>(bytes[3]) << 24);
}

constexpr u32 UpdateCrc32(u32 crc, const u8 byte)
{
	crc ^= byte;
	for (u32 bit = 0; bit < 8; bit++)
		crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
	return crc;
}

constexpr u32 Crc32(const u8* bytes, const size_t size)
{
	u32 crc = 0xFFFFFFFFU;
	for (size_t index = 0; index < size; index++)
		crc = UpdateCrc32(crc, bytes[index]);
	return crc ^ 0xFFFFFFFFU;
}

constexpr u32 NormalizedRuntimeCrc32(
	const u8* bytes, const size_t size, const u32 expected_primary_extent)
{
	u32 crc = 0xFFFFFFFFU;
	for (size_t index = 0; index < size; index++)
	{
		u8 byte = bytes[index];
		if (index >= VUM_PRIMARY_END_OFFSET && index < VUM_PRIMARY_END_OFFSET + sizeof(u32))
		{
			const size_t byte_index = index - VUM_PRIMARY_END_OFFSET;
			byte = static_cast<u8>(expected_primary_extent >> (byte_index * 8U));
		}
		crc = UpdateCrc32(crc, byte);
	}
	return crc ^ 0xFFFFFFFFU;
}

constexpr void StoreU32(std::array<u8, VUM_MINIMUM_BYTES>* bytes, const size_t offset, const u32 value)
{
	for (size_t index = 0; index < sizeof(value); index++)
		(*bytes)[offset + index] = static_cast<u8>(value >> (index * 8U));
}

constexpr std::array<u8, VUM_MINIMUM_BYTES> MakeNormalizationSelfTestSpan(const u32 base)
{
	std::array<u8, VUM_MINIMUM_BYTES> bytes = {};
	for (size_t index = 0; index < bytes.size(); index++)
		bytes[index] = static_cast<u8>((index * 37U + 11U) & 0xFFU);
	StoreU32(&bytes, VUM_PRIMARY_END_OFFSET, base + VUM_MINIMUM_BYTES);
	return bytes;
}

constexpr auto CRC_SELF_TEST_A = MakeNormalizationSelfTestSpan(0x00100000U);
constexpr auto CRC_SELF_TEST_B = MakeNormalizationSelfTestSpan(0x00600000U);
constexpr auto CRC_SELF_TEST_FILE_RELATIVE = MakeNormalizationSelfTestSpan(0U);
static_assert(Crc32(CRC_SELF_TEST_A.data(), CRC_SELF_TEST_A.size()) !=
	Crc32(CRC_SELF_TEST_B.data(), CRC_SELF_TEST_B.size()));
static_assert(NormalizedRuntimeCrc32(
	CRC_SELF_TEST_A.data(), CRC_SELF_TEST_A.size(), VUM_MINIMUM_BYTES) ==
	NormalizedRuntimeCrc32(
		CRC_SELF_TEST_B.data(), CRC_SELF_TEST_B.size(), VUM_MINIMUM_BYTES));
static_assert(NormalizedRuntimeCrc32(
	CRC_SELF_TEST_A.data(), CRC_SELF_TEST_A.size(), VUM_MINIMUM_BYTES) ==
	Crc32(CRC_SELF_TEST_FILE_RELATIVE.data(), CRC_SELF_TEST_FILE_RELATIVE.size()));

bool Increment(u64* value)
{
	if (*value == std::numeric_limits<u64>::max())
		return false;
	++(*value);
	return true;
}

void FailLocked(const char* reason, const char* diagnostic)
{
	if (s_state.phase == Phase::Failed || s_state.phase == Phase::Finalized)
		return;

	s_state.phase = Phase::Failed;
	s_state.failure_reason = reason;
	s_state.stop_reason = "failure";
	s_armed.store(false, std::memory_order_release);
	Console.Error("[OmegaVumReadTrace] %s", diagnostic);
}

bool IsRetailEeRamMode()
{
	return !EmuConfig.Cpu.ExtraMemory && Ps2MemSize::ExposedRam == RETAIL_EE_RAM_BYTES;
}

bool RequireRetailEeRamModeLocked()
{
	if (IsRetailEeRamMode())
		return true;

	FailLocked("runtime_identity_changed",
		"The retail 32 MiB EE RAM mode changed while the VUM trace owned observations.");
	return false;
}

void RequestShutdown()
{
	if (!s_shutdown_requested.exchange(true, std::memory_order_acq_rel))
		Host::RequestVMShutdown(false, false, false);
}

bool ParseConfigurationLocked()
{
	s_state.phase = Phase::Configured;

	const char* output = GetEnv("OMEGA_VUM_TRACE_OUTPUT");
	if (!output)
	{
		FailLocked("invalid_environment", "OMEGA_VUM_TRACE_OUTPUT is required.");
		return false;
	}
	s_state.output_path = output;
	const std::string temporary_output = TemporaryOutputPathLocked();
	if (FileSystem::FileExists(s_state.output_path.c_str()) ||
		FileSystem::DirectoryExists(s_state.output_path.c_str()) ||
		FileSystem::FileExists(temporary_output.c_str()) ||
		FileSystem::DirectoryExists(temporary_output.c_str()))
	{
		FailLocked("output_already_exists", "OMEGA_VUM_TRACE_OUTPUT and its temporary sibling must not already exist.");
		return false;
	}
	s_state.output_ready = true;

	const char* disc_crc = GetEnv("OMEGA_VUM_EXPECTED_DISC_CRC");
	if (!disc_crc || std::strlen(disc_crc) != 8U ||
		!ParseU32(disc_crc, 16, &s_state.expected_disc_crc) || s_state.expected_disc_crc == 0)
	{
		FailLocked("invalid_environment",
			"OMEGA_VUM_EXPECTED_DISC_CRC must contain exactly eight hexadecimal digits.");
		return false;
	}

	if (!ParseU32(GetEnv("OMEGA_VUM_EXPECTED_SIZE"), 10, &s_state.expected_primary_extent) ||
		s_state.expected_primary_extent < VUM_MINIMUM_BYTES ||
		(s_state.expected_primary_extent % 16U) != 0 ||
		s_state.expected_primary_extent > RETAIL_EE_RAM_BYTES)
	{
		FailLocked("invalid_environment",
			"OMEGA_VUM_EXPECTED_SIZE must fit the retail 32 MiB EE RAM and be 16-byte aligned.");
		return false;
	}

	const char* expected_crc32 = GetEnv("OMEGA_VUM_EXPECTED_CRC32");
	if (!expected_crc32 || std::strlen(expected_crc32) != 8U ||
		!ParseU32(expected_crc32, 16, &s_state.expected_crc32))
	{
		FailLocked("invalid_environment",
			"OMEGA_VUM_EXPECTED_CRC32 must be the eight-digit CRC32 of the file-relative primary VUM span.");
		return false;
	}

	if (!ParseU64(GetEnv("OMEGA_VUM_TRACE_MAX_FRAMES"), &s_state.maximum_frames) ||
		s_state.maximum_frames == 0 || s_state.maximum_frames > MAX_TRACE_FRAMES)
	{
		FailLocked("invalid_environment", "OMEGA_VUM_TRACE_MAX_FRAMES must be between 1 and 10000.");
		return false;
	}

	if (!ParseU64(GetEnv("OMEGA_VUM_TRACE_QUIET_FRAMES"), &s_state.quiet_frames) ||
		s_state.quiet_frames == 0 || s_state.quiet_frames > s_state.maximum_frames)
	{
		FailLocked("invalid_environment", "OMEGA_VUM_TRACE_QUIET_FRAMES must be positive and no greater than the maximum frame count.");
		return false;
	}

#if !defined(_WIN32) || (!defined(_M_X64) && !defined(_M_AMD64) && !defined(__x86_64__) && \
	!defined(__amd64__))
	FailLocked("unsupported_host", "The tracer requires a Windows x64 host build.");
	return false;
#endif

	if (!EmuConfig.Cpu.Recompiler.EnableEE)
	{
		FailLocked("unsupported_execution_mode", "The tracer requires the EE recompiler.");
		return false;
	}
	if (!IsRetailEeRamMode())
	{
		FailLocked("unsupported_execution_mode",
			"The tracer requires retail 32 MiB EE RAM; ExtraMemory/devkit RAM is unsupported.");
		return false;
	}

	if (CBreakPoints::GetNumMemchecks() != 0)
	{
		FailLocked("ordinary_memcheck_present", "Remove ordinary debugger memchecks before tracing.");
		return false;
	}
	if (CBreakPoints::GetNumBreakpoints() != 0)
	{
		FailLocked("ordinary_breakpoint_present", "Remove ordinary debugger address breakpoints before tracing.");
		return false;
	}

	if (VMManager::GetDiscCRC() != s_state.expected_disc_crc)
	{
		FailLocked("wrong_disc", "The active disc CRC does not match the privately configured owner gate.");
		return false;
	}

	return true;
}

bool SelectRuntimeCopiesLocked()
{
	if (!RequireRetailEeRamModeLocked())
		return false;

	const u32 ram_size = RETAIL_EE_RAM_BYTES;
	const u32 last_base = ram_size - s_state.expected_primary_extent;
	size_t crc_candidate_count = 0;
	u64 crc_bytes = 0;
	for (u32 base = 0; base <= last_base; base += 16U)
	{
		const u8* candidate = &eeMem->Main[base];
		if (candidate[0] != 'V' || candidate[1] != 'U' || candidate[2] != 'M' || candidate[3] != 'S')
			continue;

		const u64 runtime_primary_end = static_cast<u64>(base) + s_state.expected_primary_extent;
		if (runtime_primary_end > std::numeric_limits<u32>::max() ||
			ReadU32(candidate + VUM_PRIMARY_END_OFFSET) != static_cast<u32>(runtime_primary_end))
		{
			continue;
		}

		if (!CanInspectCrcCandidate(
				crc_candidate_count, crc_bytes, s_state.expected_primary_extent))
		{
			FailLocked("capacity_exceeded", "Too many bounded runtime VUM CRC candidates were inspected.");
			return false;
		}
		++crc_candidate_count;
		crc_bytes += s_state.expected_primary_extent;

		if (NormalizedRuntimeCrc32(
				candidate, s_state.expected_primary_extent, s_state.expected_primary_extent) !=
			s_state.expected_crc32)
			continue;

		if (s_state.spans.size() == MAX_SELECTED_COPIES)
		{
			FailLocked("capacity_exceeded", "Too many exact runtime VUM copies were selected.");
			return false;
		}
		s_state.spans.push_back({base, s_state.expected_primary_extent});
	}

	if (s_state.spans.empty())
	{
		FailLocked("runtime_copy_not_found", "No exact normalized runtime VUM copy was found in EE RAM.");
		return false;
	}

	std::sort(s_state.spans.begin(), s_state.spans.end(), [](const Span& lhs, const Span& rhs) {
		return lhs.base < rhs.base;
	});
	for (size_t index = 1; index < s_state.spans.size(); index++)
	{
		const u64 previous_end = static_cast<u64>(s_state.spans[index - 1].base) + s_state.spans[index - 1].size;
		if (previous_end > s_state.spans[index].base)
		{
			FailLocked("overlapping_runtime_copies", "Exact runtime VUM selections overlap.");
			return false;
		}
	}

	return true;
}

bool RevalidateRuntimeCopiesLocked()
{
	if (!RequireRetailEeRamModeLocked())
		return false;

	for (const Span& span : s_state.spans)
	{
		const u64 span_end = static_cast<u64>(span.base) + span.size;
		if (span.size != s_state.expected_primary_extent || span_end > RETAIL_EE_RAM_BYTES)
		{
			FailLocked("runtime_copy_changed",
				"A selected runtime VUM span is no longer bounded by retail EE RAM.");
			return false;
		}

		const u8* candidate = &eeMem->Main[span.base];
		if (candidate[0] != 'V' || candidate[1] != 'U' || candidate[2] != 'M' || candidate[3] != 'S' ||
			ReadU32(candidate + VUM_PRIMARY_END_OFFSET) != static_cast<u32>(span_end) ||
			NormalizedRuntimeCrc32(candidate, span.size, s_state.expected_primary_extent) !=
				s_state.expected_crc32)
		{
			FailLocked("runtime_copy_changed", "A selected runtime VUM copy changed before finalization.");
			return false;
		}
	}

	return true;
}

bool FindGuestSpanLocked(const u32 address, const u64 byte_count, u32* relative_offset)
{
	const u64 access_end = static_cast<u64>(address) + byte_count;
	if (access_end > (static_cast<u64>(std::numeric_limits<u32>::max()) + 1U))
	{
		FailLocked("arithmetic_overflow", "An EE load range overflowed.");
		return false;
	}

	for (const Span& span : s_state.spans)
	{
		const u64 span_end = static_cast<u64>(span.base) + span.size;
		const bool overlaps = static_cast<u64>(address) < span_end && access_end > span.base;
		if (!overlaps)
			continue;
		if (address < span.base || access_end > span_end)
		{
			FailLocked("dropped_boundary_access", "An EE load crossed a selected VUM boundary.");
			return false;
		}
		*relative_offset = address - span.base;
		return true;
	}

	return false;
}

bool FindHostSpanLocked(const u32* source, const u64 byte_count, u32* relative_offset)
{
	const uptr source_begin = reinterpret_cast<uptr>(source);
	if (byte_count > std::numeric_limits<uptr>::max() - source_begin)
	{
		FailLocked("arithmetic_overflow", "A VIF source range overflowed.");
		return false;
	}
	const uptr source_end = source_begin + static_cast<uptr>(byte_count);
	const uptr ram_begin = reinterpret_cast<uptr>(eeMem->Main);

	for (const Span& span : s_state.spans)
	{
		const uptr span_begin = ram_begin + span.base;
		const uptr span_end = span_begin + span.size;
		const bool overlaps = source_begin < span_end && source_end > span_begin;
		if (!overlaps)
			continue;
		if (source_begin < span_begin || source_end > span_end)
		{
			FailLocked("dropped_boundary_access", "A VIF source crossed a selected VUM boundary.");
			return false;
		}
		*relative_offset = static_cast<u32>(source_begin - span_begin);
		return true;
	}

	return false;
}

bool BuildJsonLocked(std::string* json)
{
	const char* status = (s_state.phase == Phase::Failed) ? "failed" :
		(!s_state.has_event ? "inconclusive" :
			((s_state.stop_reason == "vm_shutdown") ? "partial" : "complete"));
	json->clear();
	const auto append = [json](const std::string_view fragment) {
		if (!CanAppendReportBytes(json->size(), fragment.size()))
			return false;
		json->append(fragment);
		return true;
	};

	if (!append("{\n  \"schema\": \"omega-vum-read-trace-v1\",\n") ||
		!append(fmt::format("  \"status\": \"{}\",\n", status)) ||
		!append(fmt::format("  \"stop_reason\": \"{}\",\n", s_state.stop_reason)))
	{
		return false;
	}
	if (!s_state.failure_reason.empty())
	{
		if (!append(fmt::format("  \"failure_reason\": \"{}\",\n", s_state.failure_reason)))
			return false;
	}
	if (!append(fmt::format("  \"selected_copy_count\": {},\n", s_state.spans.size())) ||
		!append(fmt::format("  \"frame_count\": {},\n", s_state.frame_count)) ||
		!append(fmt::format("  \"matching_event_observed\": {},\n",
			s_state.has_event ? "true" : "false")) ||
		!append("  \"ee_reads\": ["))
	{
		return false;
	}

	bool first = true;
	if (s_state.phase != Phase::Failed)
	{
		for (const auto& [key, count] : s_state.reads)
		{
			if (!append(first ? "\n" : ",\n"))
				return false;
			first = false;
			if (!append(fmt::format(
					"    {{\"relative_offset\": {}, \"width\": {}, \"execution_count\": {}}}",
					key.relative_offset, key.width, count)))
			{
				return false;
			}
		}
	}
	if (!append(first ? "],\n" : "\n  ],\n"))
		return false;

	struct SiteSummary
	{
		u32 width;
		u64 executions;
		u32 minimum;
		u32 maximum;
		size_t distinct;
	};
	std::vector<SiteSummary> summaries;
	if (s_state.phase != Phase::Failed)
	{
		for (const SiteState& site : s_state.sites)
		{
			if (site.execution_count == 0)
				continue;
			summaries.push_back({site.width, site.execution_count, *site.relative_offsets.begin(),
				*site.relative_offsets.rbegin(), site.relative_offsets.size()});
		}
	}
	std::sort(summaries.begin(), summaries.end(), [](const SiteSummary& lhs, const SiteSummary& rhs) {
		return std::tie(lhs.minimum, lhs.maximum, lhs.width, lhs.executions, lhs.distinct) <
			std::tie(rhs.minimum, rhs.maximum, rhs.width, rhs.executions, rhs.distinct);
	});
	if (!append("  \"anonymous_sites\": ["))
		return false;
	for (size_t index = 0; index < summaries.size(); index++)
	{
		const SiteSummary& summary = summaries[index];
		if (!append((index == 0) ? "\n" : ",\n") ||
			!append(fmt::format("    {{\"anonymous_site\": {}, \"width\": {}, \"execution_count\": {}, "
				"\"distinct_relative_offset_count\": {}, \"minimum_relative_offset\": {}, "
				"\"maximum_relative_offset\": {}, \"loop_candidate_heuristic\": {}}}", index,
				summary.width, summary.executions, summary.distinct, summary.minimum, summary.maximum,
				(summary.executions > 1 && summary.distinct > 1) ? "true" : "false")))
		{
			return false;
		}
	}
	if (!append(summaries.empty() ? "],\n" : "\n  ],\n") ||
		!append("  \"vif1_unpack_chunks\": ["))
	{
		return false;
	}

	first = true;
	if (s_state.phase != Phase::Failed)
	{
		for (const auto& [key, count] : s_state.vif_events)
		{
			if (!append(first ? "\n" : ",\n"))
				return false;
			first = false;
			if (!append(fmt::format("    {{\"source_relative_offset\": {}, \"source_width\": 4, "
					"\"source_word_count\": {}, \"remaining_output_element_count_before_chunk\": {}, "
					"\"event_count\": {}}}", key.source_relative_offset, key.source_word_count,
					key.remaining_output_element_count_before_chunk, count)))
			{
				return false;
			}
		}
	}
	return append(first ? "]\n" : "\n  ]\n") && append("}\n");
}

void ScrubStateLocked()
{
	std::fill(s_state.output_path.begin(), s_state.output_path.end(), '\0');
	s_state.expected_disc_crc = 0;
	s_state.expected_primary_extent = 0;
	s_state.expected_crc32 = 0;
	for (Span& span : s_state.spans)
		span = {};
	while (!s_state.site_tokens.empty())
	{
		auto node = s_state.site_tokens.extract(s_state.site_tokens.begin());
		node.key() = 0;
		node.mapped() = 0;
	}
	State finalized;
	finalized.phase = Phase::Finalized;
	s_state = std::move(finalized);
}
} // namespace

bool IsRequested()
{
	const char* value = GetEnv("OMEGA_VUM_TRACE");
	return value && std::strcmp(value, "1") == 0;
}

bool IsArmed()
{
	return s_armed.load(std::memory_order_acquire);
}

void OnSavestateLoadStarted()
{
	if (!IsRequested())
		return;

	s_armed.store(false, std::memory_order_release);
	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
		{
			s_state = {};
			s_shutdown_requested.store(false, std::memory_order_release);
			if (ParseConfigurationLocked())
				s_state.phase = Phase::LoadingSavestate;
		}
		else if (s_state.phase != Phase::Failed)
		{
			FailLocked("unexpected_savestate_reload",
				"A second savestate load interrupted the bounded VUM trace.");
		}
		request_shutdown = s_state.phase == Phase::Failed;
	}
	if (request_shutdown)
		RequestShutdown();
}

void OnSavestateLoadFailed()
{
	if (!IsRequested())
		return;

	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase != Phase::Failed && s_state.phase != Phase::Finalized)
			FailLocked("savestate_load_failed", "The required savestate did not load successfully.");
		request_shutdown = s_state.phase == Phase::Failed;
	}
	if (request_shutdown)
		RequestShutdown();
}

bool PrepareAfterSavestateLoad()
{
	s_armed.store(false, std::memory_order_release);
	if (!IsRequested())
		return true;

	std::lock_guard lock(s_mutex);
	if (s_state.phase != Phase::LoadingSavestate)
	{
		if (s_state.phase != Phase::Failed)
		{
			FailLocked("unexpected_savestate_reload",
				"The VUM trace was not in its one permitted savestate-load phase.");
		}
		return false;
	}
	if (!RequireRetailEeRamModeLocked())
		return false;
	if (!SelectRuntimeCopiesLocked())
		return false;

	s_state.phase = Phase::Prepared;
	s_state.stop_reason = "vm_shutdown";
	return true;
}

bool CommitPreparedArm()
{
	if (!IsRequested())
		return true;

	bool request_shutdown = false;
	bool committed = false;
	size_t selected_copy_count = 0;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase != Phase::Prepared)
		{
			if (s_state.phase != Phase::Failed)
			{
				FailLocked("unexpected_savestate_reload",
					"The coordinated VUM arm was committed outside its prepared savestate lifecycle.");
			}
			request_shutdown = s_state.phase == Phase::Failed;
		}
		else
		{
			s_state.phase = Phase::Armed;
			s_armed.store(true, std::memory_order_release);
			selected_copy_count = s_state.spans.size();
			committed = true;
		}
	}
	if (request_shutdown)
		RequestShutdown();
	if (committed)
		Console.WriteLn("[OmegaVumReadTrace] Armed on %zu exact runtime VUM copy/copies.", selected_copy_count);
	return committed;
}

void AbortSavestateArm()
{
	if (!IsRequested())
		return;

	s_armed.store(false, std::memory_order_release);
	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
			return;
		if (s_state.phase != Phase::Failed)
		{
			FailLocked("savestate_load_failed",
				"The coordinated Omega savestate arming transaction did not complete.");
		}
		request_shutdown = s_state.phase == Phase::Failed;
	}
	if (request_shutdown)
		RequestShutdown();
}

bool RequireArmedAfterBoot()
{
	if (!IsRequested() || IsArmed())
		return true;

	std::lock_guard lock(s_mutex);
	if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
	{
		s_state = {};
		s_shutdown_requested.store(false, std::memory_order_release);
		if (ParseConfigurationLocked())
			FailLocked("savestate_required", "Tracing requires an initial savestate.");
	}
	return false;
}

void OnVmResetStarted()
{
	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
			return;
		if (s_state.phase != Phase::Failed)
		{
			FailLocked("vm_reset_started",
				"A VM reset started while the VUM trace owned observations; the trace was discarded.");
		}
		request_shutdown = s_state.phase == Phase::Failed;
	}
	if (request_shutdown)
		RequestShutdown();
}

u32 RegisterEeLoadSite(const u32 guest_pc, const u32 width)
{
	if (!IsArmed())
		return 0;

	bool request_shutdown = false;
	u32 token = 0;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase != Phase::Armed)
			return 0;
		if (!RequireRetailEeRamModeLocked())
		{
			request_shutdown = true;
		}
		else if (width != 1 && width != 2 && width != 4 && width != 8 && width != 16)
		{
			FailLocked("unsupported_load_width", "The EE recompiler produced an unsupported load width.");
			request_shutdown = true;
		}
		else
		{
			const u64 private_key = (static_cast<u64>(guest_pc) << 8) | width;
			const auto found = s_state.site_tokens.find(private_key);
			if (found != s_state.site_tokens.end())
				token = found->second;
			else if (s_state.sites.size() == MAX_LOAD_SITES)
			{
				FailLocked("capacity_exceeded", "The anonymous EE load-site table is full.");
				request_shutdown = true;
			}
			else
			{
				token = static_cast<u32>(s_state.sites.size() + 1U);
				s_state.site_tokens.emplace(private_key, token);
				s_state.sites.push_back({width, 0, {}});
			}
		}
	}
	if (request_shutdown)
		RequestShutdown();
	return token;
}

void OnEeLoad(const u32 standardized_address, const u32 opaque_site_token)
{
	if (!IsArmed())
		return;

	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase != Phase::Armed)
			return;
		if (!RequireRetailEeRamModeLocked())
		{
			request_shutdown = true;
		}
		else if (opaque_site_token == 0 || static_cast<size_t>(opaque_site_token) > s_state.sites.size())
		{
			FailLocked("dropped_site_token", "An EE load arrived with an invalid anonymous site token.");
			request_shutdown = true;
		}
		else
		{
			SiteState& site = s_state.sites[opaque_site_token - 1U];
			u32 relative_offset = 0;
			const bool matched = FindGuestSpanLocked(standardized_address, site.width, &relative_offset);
			if (s_state.phase == Phase::Failed)
				request_shutdown = true;
			else if (matched)
			{
				if ((standardized_address % site.width) != 0)
				{
					FailLocked("unaligned_access", "An unaligned EE load touched a selected VUM span.");
					request_shutdown = true;
				}
				else
				{
					const ReadKey read_key{relative_offset, site.width};
					auto read = s_state.reads.find(read_key);
					const bool new_read = read == s_state.reads.end();
					const bool new_site_offset = site.relative_offsets.find(relative_offset) == site.relative_offsets.end();
					if ((new_read && s_state.reads.size() >= MAX_REPORT_LIST_ITEMS) ||
						(new_site_offset &&
							s_state.site_offset_membership_count >= MAX_SITE_OFFSET_MEMBERSHIPS))
					{
						FailLocked("capacity_exceeded", "An EE trace aggregate table is full.");
						request_shutdown = true;
					}
					else if ((!new_read && read->second == std::numeric_limits<u64>::max()) ||
						site.execution_count == std::numeric_limits<u64>::max())
					{
						FailLocked("counter_overflow", "An EE trace counter overflowed.");
						request_shutdown = true;
					}
					else
					{
						if (new_read)
							read = s_state.reads.emplace(read_key, 0).first;
						++read->second;
						++site.execution_count;
						if (new_site_offset)
						{
							site.relative_offsets.insert(relative_offset);
							++s_state.site_offset_membership_count;
						}
						s_state.has_event = true;
						s_state.last_event_frame = s_state.frame_count;
					}
				}
			}
		}
	}
	if (request_shutdown)
		RequestShutdown();
}

void OnUnsupportedEeLoad()
{
	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase == Phase::Armed)
		{
			if (RequireRetailEeRamModeLocked())
				FailLocked("unsupported_load_width", "The EE recompiler encountered an unsupported load form.");
			request_shutdown = true;
		}
	}
	if (request_shutdown)
		RequestShutdown();
}

void OnOrdinaryMemcheckDetected()
{
	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase == Phase::Armed)
		{
			if (RequireRetailEeRamModeLocked())
				FailLocked("ordinary_memcheck_present", "An ordinary debugger memcheck was enabled while tracing.");
			request_shutdown = true;
		}
	}
	if (request_shutdown)
		RequestShutdown();
}

void OnVif1Unpack(const u32* source, const u32 source_word_count,
	const u32 remaining_output_element_count_before_chunk)
{
	if (!IsArmed() || !source || source_word_count == 0)
		return;

	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase != Phase::Armed)
			return;
		if (!RequireRetailEeRamModeLocked())
		{
			request_shutdown = true;
		}
		else
		{
			const u64 source_bytes = static_cast<u64>(source_word_count) * sizeof(u32);
			u32 relative_offset = 0;
			const bool matched = FindHostSpanLocked(source, source_bytes, &relative_offset);
			if (s_state.phase == Phase::Failed)
			{
				request_shutdown = true;
			}
			else if (matched)
			{
				if ((reinterpret_cast<uptr>(source) % alignof(u32)) != 0 || (relative_offset % sizeof(u32)) != 0)
				{
					FailLocked("unaligned_access", "An unaligned VIF1 source touched a selected VUM span.");
					request_shutdown = true;
				}
				else
				{
					const VifKey key{
						relative_offset, source_word_count, remaining_output_element_count_before_chunk};
					if (s_state.vif_events.size() >= MAX_REPORT_LIST_ITEMS &&
						s_state.vif_events.find(key) == s_state.vif_events.end())
					{
						FailLocked("capacity_exceeded", "The VIF1 aggregate table is full.");
						request_shutdown = true;
					}
					else
					{
						u64& count = s_state.vif_events[key];
						if (!Increment(&count))
						{
							FailLocked("counter_overflow", "A VIF1 trace counter overflowed.");
							request_shutdown = true;
						}
						else
						{
							s_state.has_event = true;
							s_state.last_event_frame = s_state.frame_count;
						}
					}
				}
			}
		}
	}
	if (request_shutdown)
		RequestShutdown();
}

void OnVSync()
{
	if (!IsArmed())
		return;

	bool request_shutdown = false;
	{
		std::lock_guard lock(s_mutex);
		if (s_state.phase != Phase::Armed)
			return;
		if (!RequireRetailEeRamModeLocked())
		{
			request_shutdown = true;
		}
		else if (CBreakPoints::GetNumBreakpoints() != 0)
		{
			FailLocked("ordinary_breakpoint_present", "An ordinary debugger address breakpoint was enabled while tracing.");
			request_shutdown = true;
		}
		else if (CBreakPoints::GetNumMemchecks() != 0)
		{
			FailLocked("ordinary_memcheck_present", "An ordinary debugger memcheck was enabled while tracing.");
			request_shutdown = true;
		}
		else if (!EmuConfig.Cpu.Recompiler.EnableEE || VMManager::GetDiscCRC() != s_state.expected_disc_crc)
		{
			FailLocked("runtime_identity_changed", "The execution mode or disc identity changed while tracing.");
			request_shutdown = true;
		}
		else if (!Increment(&s_state.frame_count))
		{
			FailLocked("counter_overflow", "The trace frame counter overflowed.");
			request_shutdown = true;
		}
		else if (s_state.frame_count >= s_state.maximum_frames)
		{
			s_state.stop_reason = "maximum_frames";
			s_state.phase = Phase::Stopping;
			s_armed.store(false, std::memory_order_release);
			request_shutdown = true;
		}
		else if (s_state.has_event &&
			s_state.frame_count - s_state.last_event_frame >= s_state.quiet_frames)
		{
			s_state.stop_reason = "quiet_frames";
			s_state.phase = Phase::Stopping;
			s_armed.store(false, std::memory_order_release);
			request_shutdown = true;
		}
	}
	if (request_shutdown)
		RequestShutdown();
}

void Shutdown()
{
	s_armed.store(false, std::memory_order_release);
	std::lock_guard lock(s_mutex);
	if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
		return;
	if (!s_state.output_ready)
	{
		Console.Error("[OmegaVumReadTrace] No unique sanitized report target was available.");
		ScrubStateLocked();
		return;
	}
	if (s_state.phase != Phase::Failed && !s_state.spans.empty())
		RevalidateRuntimeCopiesLocked();

	std::string json;
	if (!BuildJsonLocked(&json))
	{
		FailLocked("capacity_exceeded", "The sanitized VUM report exceeded its fixed byte ceiling.");
		json.clear();
		if (!BuildJsonLocked(&json))
		{
			Console.Error("[OmegaVumReadTrace] The bounded failure report could not be serialized.");
			ScrubStateLocked();
			return;
		}
	}

	const ExclusivePublishResult publication = s_state.output_path.empty() ? ExclusivePublishResult{} :
		PublishExclusiveNoLog(s_state.output_path, json);
	if (!publication.published)
	{
		Console.Error("[OmegaVumReadTrace] Failed to exclusively publish the sanitized JSON report.");
		if (!publication.cleanup_confirmed)
			Console.Error("[OmegaVumReadTrace] Temporary report cleanup could not be confirmed.");
	}
	else
	{
		Console.WriteLn("[OmegaVumReadTrace] Sanitized JSON report finalized.");
	}
	ScrubStateLocked();
}
} // namespace OmegaVumReadTrace
