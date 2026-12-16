// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "OmegaSceneTrace.h"

#include "Config.h"
#include "DebugTools/Breakpoints.h"
#include "Host.h"
#include "Memory.h"
#include "OmegaSceneTraceModel.h"
#include "Patch.h"
#include "VMManager.h"

#include "common/Console.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#endif

namespace OmegaSceneTrace
{
	namespace
	{
		using namespace OmegaSceneTraceModel;

		constexpr u32 RETAIL_EE_RAM_BYTES = Ps2MemSize::MainRam;
		constexpr u32 MAX_FRAMES = 600;
		constexpr u32 MAX_SPANS = 16;
		constexpr u32 MAX_SITES = 512;
		constexpr u32 MAX_RECORDS = 16384;
		constexpr u32 MAX_CAMERA_COMPONENTS = 64;
		constexpr u32 MAX_INL_ROWS = 32768;
		constexpr u32 MAX_VIF_ROWS = 32768;
		constexpr u32 MAX_DRAWS = 32768;
		constexpr u32 MAX_EDGES = 131072;
		constexpr u32 MAX_GS_STATE_KEYS = 4096;
		constexpr u32 MAX_GS_VERTEX_BUFFERS = 3;
		constexpr u32 MAX_GS_VERTEX_INDICES = 1U << 16;
		constexpr u32 MAX_ENVIRONMENT_BYTES = 64 * 1024;
		constexpr size_t MAX_OUTPUT_BYTES = 16 * 1024 * 1024;
		constexpr u32 RECORD_TAG_BITS = 16;
		constexpr u32 RECORD_TAG_MASK = (1U << RECORD_TAG_BITS) - 1U;
		constexpr std::array<u8, 16> PART_MAGIC = {
			'O', 'M', 'E', 'G', 'A', 'S', 'C', 'N', 'P', 'A', 'R', 'T', '0', '0', '0', '1'};

		static_assert(RETAIL_EE_RAM_BYTES == 32U * 1024U * 1024U);
		static_assert(MAX_FRAMES <= RECORD_TAG_MASK);
		static_assert(MAX_RECORDS <= RECORD_TAG_MASK);
		static_assert(MAX_SITES < (1U << 10));
		// Fixed serialized widths below deliberately leave several MiB of headroom
		// beneath MAX_OUTPUT_BYTES for every table at its service-enforced maximum.
		constexpr size_t MAX_FIXED_OUTPUT_BYTES = 100 + MAX_FRAMES * 4ULL + MAX_SPANS * 4ULL +
		                                          MAX_SITES * 12ULL + MAX_RECORDS * 12ULL + MAX_CAMERA_COMPONENTS * 4ULL +
		                                          MAX_VIF_ROWS * 4ULL + MAX_INL_ROWS * 28ULL + MAX_VIF_ROWS * 50ULL +
		                                          MAX_FRAMES * MAX_CAMERA_COMPONENTS * 12ULL + MAX_GS_STATE_KEYS * 4ULL +
		                                          MAX_DRAWS * 196ULL + MAX_EDGES * 8ULL;
		static_assert(MAX_FIXED_OUTPUT_BYTES <= MAX_OUTPUT_BYTES);

#ifdef _WIN32
		// Secure the runner-created output before ordinary C++ constructors or any
		// emulator child-process creation. A requested producer may never leave its
		// sole retained file handle inheritable during normal process startup.
		volatile LONG s_process_entry_output_handle_secured = 0;
		volatile ULONG_PTR s_process_entry_output_handle_value = 0;

		[[noreturn]] void RejectProcessEntryEnvironment(const UINT exit_code)
		{
			RaiseFailFastException(nullptr, nullptr, 0);
			TerminateProcess(GetCurrentProcess(), exit_code);
			for (;;)
				Sleep(INFINITE);
		}

		void __cdecl SecureInheritedOutputAtProcessEntry()
		{
			char trace_enabled[3] = {};
			SetLastError(ERROR_SUCCESS);
			const DWORD trace_length = GetEnvironmentVariableA(
				"OMEGA_SCENE_TRACE", trace_enabled, static_cast<DWORD>(std::size(trace_enabled)));
			if (trace_length == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
				return;
			if (trace_length != 1 || trace_enabled[0] != '1')
				RejectProcessEntryEnvironment(ERROR_INVALID_DATA);

			char raw_handle[32] = {};
			const DWORD handle_length = GetEnvironmentVariableA("OMEGA_SCENE_TRACE_OUTPUT_HANDLE", raw_handle,
				static_cast<DWORD>(std::size(raw_handle)));
			if (handle_length == 0 || handle_length >= std::size(raw_handle) || raw_handle[0] == '0')
				RejectProcessEntryEnvironment(ERROR_INVALID_HANDLE);

			std::uintptr_t parsed = 0;
			for (DWORD index = 0; index < handle_length; index++)
			{
				const char character = raw_handle[index];
				if (character < '0' || character > '9')
					RejectProcessEntryEnvironment(ERROR_INVALID_HANDLE);
				const std::uintptr_t digit = static_cast<std::uintptr_t>(character - '0');
				if (parsed > (std::numeric_limits<std::uintptr_t>::max() - digit) / 10)
					RejectProcessEntryEnvironment(ERROR_ARITHMETIC_OVERFLOW);
				parsed = parsed * 10 + digit;
			}
			if (parsed == 0)
				RejectProcessEntryEnvironment(ERROR_INVALID_HANDLE);

			HANDLE output = reinterpret_cast<HANDLE>(parsed);
			DWORD flags = 0;
			if (!GetHandleInformation(output, &flags) || (flags & HANDLE_FLAG_INHERIT) == 0 ||
				!SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0) ||
				!GetHandleInformation(output, &flags) || (flags & HANDLE_FLAG_INHERIT) != 0)
			{
				RejectProcessEntryEnvironment(ERROR_INVALID_HANDLE);
			}

			s_process_entry_output_handle_value = static_cast<ULONG_PTR>(parsed);
			InterlockedExchange(&s_process_entry_output_handle_secured, 1);
			return;
		}

#if defined(_MSC_VER)
#pragma section(".CRT$XCT", read)
		// /OPT:REF may otherwise discard a hand-authored CRT initializer even
		// though this translation unit also contributes referenced service code.
		// Give the initializer external C linkage and force-retain that exact
		// symbol so the inherited handle is secured before normal constructors.
		extern "C" __declspec(allocate(".CRT$XCT")) void(__cdecl* const
			omega_scene_trace_process_entry_output_guard)() = SecureInheritedOutputAtProcessEntry;
#if defined(_M_X64) || defined(_M_AMD64)
#pragma comment(linker, "/include:omega_scene_trace_process_entry_output_guard")
#else
#pragma comment(linker, "/include:_omega_scene_trace_process_entry_output_guard")
#endif
#else
		struct ProcessEntryOutputGuard
		{
			ProcessEntryOutputGuard() { SecureInheritedOutputAtProcessEntry(); }
		};
		const ProcessEntryOutputGuard s_process_entry_output_guard;
#endif
#endif

		enum class Phase : u8
		{
			Disabled,
			Configured,
			Loading,
			Prepared,
			Armed,
			CpuClosed,
			Failed,
			Finalized,
		};

		enum class SiteRole : u8
		{
			InlRead,
			CellContext,
			CellAliasContext,
			CellClear,
			CameraF32,
		};

		struct SpanConfig
		{
			u32 base = 0;
			u32 size = 0;
			u32 record_stride = 0;
			u32 expected_crc32 = 0;
			bool vif_source = false;
			SpanId model_id;
		};

		struct SiteConfig
		{
			u32 guest_pc = 0;
			u32 width = 0;
			bool store = false;
			SiteRole role = SiteRole::InlRead;
			u32 span_index = 0;
			u32 component_key = 0;
			EeSiteId model_id;
			std::array<CameraComponentId, 4> camera_components = {};
			u32 camera_component_count = 0;
		};

		struct RecordLocation
		{
			u32 span_index = 0;
			u32 record_index = 0;
		};

		struct State
		{
			Phase phase = Phase::Disabled;
			u32 expected_disc_crc = 0;
			u32 maximum_frames = 0;
			u64 output_handle_value = 0;
			std::array<u8, 32> runtime_config_digest = {};
			std::string failure_reason;
			std::vector<SpanConfig> spans;
			std::vector<SiteConfig> sites;
			std::map<u32, u32> site_indices_by_pc;
			std::map<u64, RecordLocation> record_locations_by_join_key;
			std::unique_ptr<Model> model;
			FrameId current_frame;
			RecordId current_record;
			u32 context_access_offset = 0;
			u32 context_join_key_offset = 0;
			bool has_alias_context_site = false;
			bool gs_submission_open = false;
			u32 gs_submission_tag = 0;
			std::vector<u32> private_vertex_tags;
			// Preallocated, allocation-free replacement for a per-draw unique-vertex
			// set. Indexed by the same (buffer, index) slot as private_vertex_tags;
			// a slot is "already in the current draw" iff it holds the live
			// private_draw_generation value. Avoids a heap allocation on every GS
			// primitive (the prior std::set implementation allocated a node on every
			// first-seen vertex, and a temporary set on every single call).
			std::vector<u32> private_draw_vertex_generation;
			u32 private_draw_generation = 1;
			bool private_draw_has_content = false;
		};

		std::mutex s_mutex;
		State s_state;
		std::atomic_bool s_cpu_armed{false};
		std::atomic_bool s_gs_armed{false};
		std::atomic_bool s_shutdown_requested{false};
		std::atomic<u32> s_submission_tag{0};

		void SecureWipeMemory(void* memory, const size_t size) noexcept
		{
			if (!memory || size == 0)
				return;
#ifdef _WIN32
			SecureZeroMemory(memory, size);
#else
			volatile u8* bytes = static_cast<volatile u8*>(memory);
			for (size_t index = 0; index < size; index++)
				bytes[index] = 0;
#endif
		}

		bool GetBoundedEnv(const char* name, std::string_view* value)
		{
			const char* text = std::getenv(name);
			if (!text || text[0] == '\0')
				return false;
			size_t length = 0;
			while (length <= MAX_ENVIRONMENT_BYTES && text[length] != '\0')
				++length;
			if (length == 0 || length > MAX_ENVIRONMENT_BYTES)
				return false;
			*value = std::string_view(text, length);
			return true;
		}

		template <typename T>
		bool ParseUnsigned(const std::string_view text, const int base, T* value)
		{
			static_assert(std::is_unsigned_v<T>);
			if (text.empty())
				return false;
			T parsed = 0;
			const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed, base);
			if (result.ec != std::errc() || result.ptr != text.data() + text.size())
				return false;
			*value = parsed;
			return true;
		}

		u8 HexNibble(const char value)
		{
			if (value >= '0' && value <= '9')
				return static_cast<u8>(value - '0');
			if (value >= 'a' && value <= 'f')
				return static_cast<u8>(value - 'a' + 10);
			if (value >= 'A' && value <= 'F')
				return static_cast<u8>(value - 'A' + 10);
			return 0xff;
		}

		bool ParseDigest(const std::string_view text, std::array<u8, 32>* digest)
		{
			if (text.size() != digest->size() * 2)
				return false;
			bool nonzero = false;
			for (size_t index = 0; index < digest->size(); index++)
			{
				const u8 high = HexNibble(text[index * 2]);
				const u8 low = HexNibble(text[index * 2 + 1]);
				if (high > 0xf || low > 0xf)
					return false;
				(*digest)[index] = static_cast<u8>((high << 4) | low);
				nonzero = nonzero || (*digest)[index] != 0;
			}
			return nonzero;
		}

		bool SplitExact(const std::string_view text, const char delimiter, const size_t count,
			std::array<std::string_view, 6>* fields)
		{
			if (count > fields->size())
				return false;
			size_t begin = 0;
			for (size_t index = 0; index < count; index++)
			{
				const size_t end = (index + 1 == count) ? text.size() : text.find(delimiter, begin);
				if (end == std::string_view::npos || end == begin)
					return false;
				(*fields)[index] = text.substr(begin, end - begin);
				begin = end + 1;
			}
			return begin == text.size() + 1;
		}

		u32 UpdateCrc32(u32 crc, const u8 byte)
		{
			crc ^= byte;
			for (u32 bit = 0; bit < 8; bit++)
				crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
			return crc;
		}

		u32 Crc32(const u8* bytes, const size_t size)
		{
			u32 crc = 0xffffffffU;
			for (size_t index = 0; index < size; index++)
				crc = UpdateCrc32(crc, bytes[index]);
			return crc ^ 0xffffffffU;
		}

		bool IsRetailPatchMode()
		{
			return EmuConfig.EnablePatches && EmuConfig.EnableGameFixes && !EmuConfig.EnableCheats &&
			       !EmuConfig.EnableWideScreenPatches && !EmuConfig.EnableNoInterlacingPatches &&
			       Patch::GetActivePatchesCount() == 0 && Patch::GetActiveCheatsCount() == 0;
		}

		bool IsRetailEeRamMode()
		{
			return !EmuConfig.Cpu.ExtraMemory && Ps2MemSize::ExposedRam == RETAIL_EE_RAM_BYTES;
		}

		void RequestShutdown()
		{
			if (!s_shutdown_requested.exchange(true, std::memory_order_acq_rel))
				Host::RequestVMShutdown(false, false, false);
		}

		void FailLocked(const char* reason, const char* diagnostic)
		{
			if (s_state.phase == Phase::Failed || s_state.phase == Phase::Finalized)
				return;
			s_state.phase = Phase::Failed;
			s_state.failure_reason = reason;
			s_cpu_armed.store(false, std::memory_order_release);
			s_gs_armed.store(false, std::memory_order_release);
			s_submission_tag.store(0, std::memory_order_release);
			if (s_state.model)
				s_state.model->Abort();
			Console.Error("[OmegaSceneTrace] %s", diagnostic);
		}

		bool ParseSpansLocked(const std::string_view value)
		{
			size_t begin = 0;
			while (begin < value.size())
			{
				const size_t end = value.find(';', begin);
				const std::string_view entry = value.substr(begin,
					end == std::string_view::npos ? value.size() - begin : end - begin);
				std::array<std::string_view, 6> fields = {};
				if (!SplitExact(entry, ',', 5, &fields) || s_state.spans.size() >= MAX_SPANS)
					return false;

				SpanConfig span;
				u32 one_based_ordinal = 0;
				if (!ParseUnsigned(fields[0], 10, &one_based_ordinal) ||
					one_based_ordinal != s_state.spans.size() + 1 ||
					!ParseUnsigned(fields[1], 16, &span.base) ||
					!ParseUnsigned(fields[2], 10, &span.size) || span.size == 0 ||
					!ParseUnsigned(fields[3], 10, &span.record_stride) ||
					!ParseUnsigned(fields[4], 16, &span.expected_crc32))
				{
					return false;
				}
				const u64 span_end = static_cast<u64>(span.base) + span.size;
				if ((span.base % sizeof(u32)) != 0 || (span.size % sizeof(u32)) != 0 ||
					(span.record_stride != 0 && (span.record_stride % sizeof(u32)) != 0) ||
					span_end > RETAIL_EE_RAM_BYTES ||
					(span.record_stride != 0 && (span.size % span.record_stride) != 0))
				{
					return false;
				}
				if (fields[4].size() != 8)
					return false;
				s_state.spans.push_back(span);
				if (end == std::string_view::npos)
					break;
				begin = end + 1;
				if (begin == value.size())
					return false;
			}
			if (s_state.spans.empty())
				return false;
			for (size_t lhs = 0; lhs < s_state.spans.size(); lhs++)
			{
				const u64 lhs_end = static_cast<u64>(s_state.spans[lhs].base) + s_state.spans[lhs].size;
				for (size_t rhs = lhs + 1; rhs < s_state.spans.size(); rhs++)
				{
					const u64 rhs_end = static_cast<u64>(s_state.spans[rhs].base) + s_state.spans[rhs].size;
					if (s_state.spans[lhs].base < rhs_end && s_state.spans[rhs].base < lhs_end)
						return false;
				}
			}
			return true;
		}

		bool ParseSpanFlagsLocked(const std::string_view value)
		{
			// One character per configured span: '-' is EE-only, 'v' also permits
			// VIF source correlation. Keeping flags separate makes every numeric span
			// field strict and unambiguous.
			if (value.size() != s_state.spans.size())
				return false;
			for (size_t index = 0; index < value.size(); index++)
			{
				if (value[index] != '-' && value[index] != 'v')
					return false;
				s_state.spans[index].vif_source = value[index] == 'v';
			}
			return true;
		}

		std::optional<SiteRole> ParseSiteRole(const std::string_view value)
		{
			if (value == "inl")
				return SiteRole::InlRead;
			if (value == "context")
				return SiteRole::CellContext;
			if (value == "alias")
				return SiteRole::CellAliasContext;
			if (value == "clear")
				return SiteRole::CellClear;
			if (value == "camera")
				return SiteRole::CameraF32;
			return std::nullopt;
		}

		bool ParseSitesLocked(const std::string_view value)
		{
			size_t begin = 0;
			while (begin < value.size())
			{
				const size_t end = value.find(';', begin);
				const std::string_view entry = value.substr(begin,
					end == std::string_view::npos ? value.size() - begin : end - begin);
				std::array<std::string_view, 6> fields = {};
				if (!SplitExact(entry, ',', 6, &fields) || s_state.sites.size() >= MAX_SITES)
					return false;

				SiteConfig site;
				u32 one_based_span = 0;
				const std::optional<SiteRole> role = ParseSiteRole(fields[3]);
				if (!ParseUnsigned(fields[0], 16, &site.guest_pc) || site.guest_pc == 0 ||
					(site.guest_pc % sizeof(u32)) != 0 ||
					!ParseUnsigned(fields[1], 10, &site.width) ||
					(site.width != 1 && site.width != 2 && site.width != 4 && site.width != 8 && site.width != 16) ||
					(fields[2] != "r" && fields[2] != "w") || !role.has_value() ||
					!ParseUnsigned(fields[4], 10, &one_based_span) || one_based_span == 0 ||
					one_based_span > s_state.spans.size() ||
					!ParseUnsigned(fields[5], 10, &site.component_key))
				{
					return false;
				}
				site.store = fields[2] == "w";
				site.role = *role;
				site.span_index = one_based_span - 1;
				s_state.has_alias_context_site =
					s_state.has_alias_context_site || site.role == SiteRole::CellAliasContext;
				const SpanConfig& target_span = s_state.spans[site.span_index];
				if ((site.role == SiteRole::CellContext || site.role == SiteRole::CellAliasContext) &&
					(site.store || site.width != sizeof(u32)))
				{
					return false;
				}
				if (site.role == SiteRole::InlRead && site.store)
					return false;
				if (site.role == SiteRole::CellClear && (!site.store || site.width != sizeof(u32)))
					return false;
				if ((site.role == SiteRole::InlRead || site.role == SiteRole::CellContext) &&
					target_span.record_stride == 0)
					return false;
				if (site.role == SiteRole::CellAliasContext && target_span.record_stride < 2 * sizeof(u32))
					return false;
				if (site.role == SiteRole::CameraF32)
				{
					if (site.store || (site.width != sizeof(float) && site.width != 4 * sizeof(float)))
						return false;
					site.camera_component_count = site.width / sizeof(float);
					if (site.component_key == 0 ||
						site.component_key > MAX_CAMERA_COMPONENTS - site.camera_component_count + 1)
						return false;
				}
				else if (site.component_key != 0)
				{
					return false;
				}
				if (!s_state.site_indices_by_pc.emplace(site.guest_pc,
												   static_cast<u32>(s_state.sites.size()))
						 .second)
				{
					return false;
				}
				s_state.sites.push_back(site);
				if (end == std::string_view::npos)
					break;
				begin = end + 1;
				if (begin == value.size())
					return false;
			}
			return !s_state.sites.empty();
		}

		bool ParseContextOffsetsLocked(const std::string_view value)
		{
			std::array<std::string_view, 6> fields = {};
			return SplitExact(value, ',', 2, &fields) &&
			       ParseUnsigned(fields[0], 10, &s_state.context_access_offset) &&
			       ParseUnsigned(fields[1], 10, &s_state.context_join_key_offset) &&
			       s_state.context_access_offset <= 4096 && s_state.context_join_key_offset <= 4096 &&
			       (s_state.context_join_key_offset % alignof(u32)) == 0;
		}

		bool InitializeModelLocked()
		{
			s_state.private_vertex_tags.assign(
				static_cast<size_t>(MAX_GS_VERTEX_BUFFERS) * MAX_GS_VERTEX_INDICES, 0);
			s_state.private_draw_vertex_generation.assign(
				static_cast<size_t>(MAX_GS_VERTEX_BUFFERS) * MAX_GS_VERTEX_INDICES, 0);
			s_state.private_draw_generation = 1;
			s_state.private_draw_has_content = false;
			Limits limits;
			limits.frames = s_state.maximum_frames;
			limits.spans = MAX_SPANS;
			limits.ee_sites = MAX_SITES;
			limits.records = MAX_RECORDS;
			limits.camera_components = MAX_CAMERA_COMPONENTS;
			limits.inl_rows = MAX_INL_ROWS;
			limits.vif_rows = MAX_VIF_ROWS;
			limits.draws = MAX_DRAWS;
			limits.edges = MAX_EDGES;
			limits.gs_state_keys = MAX_GS_STATE_KEYS;
			s_state.model = std::make_unique<Model>(limits);

			for (size_t index = 0; index < s_state.spans.size(); index++)
			{
				SpanConfig& span = s_state.spans[index];
				const auto result = s_state.model->InternSpan(
					PrivateKey{0x5350414e00000000ULL | static_cast<u64>(index + 1),
						(static_cast<u64>(span.base) << 32) | span.size});
				if (!result)
					return false;
				span.model_id = result.value;
			}

			for (size_t index = 0; index < s_state.sites.size(); index++)
			{
				SiteConfig& site = s_state.sites[index];
				const auto site_result = s_state.model->InternEeSite(s_state.spans[site.span_index].model_id,
					PrivateKey{0x5349544500000000ULL | static_cast<u64>(site.role),
						(static_cast<u64>(site.guest_pc) << 32) | site.width},
					site.width);
				if (!site_result)
					return false;
				site.model_id = site_result.value;
				if (site.role == SiteRole::CameraF32)
				{
					for (u32 component_index = 0; component_index < site.camera_component_count; component_index++)
					{
						const auto component = s_state.model->InternCameraComponent(
							PrivateKey{0x43414d4552410000ULL, site.component_key + component_index});
						if (!component)
							return false;
						site.camera_components[component_index] = component.value;
					}
				}
			}
			return true;
		}

		bool ParseConfigurationLocked()
		{
			s_state.phase = Phase::Configured;
			std::string_view value;
			// Adopt the already-secured retained handle first so every later parse
			// failure still has a single owner which Shutdown() can close.
			u64 requested_output_handle = 0;
#ifdef _WIN32
			static_assert(sizeof(ULONG_PTR) == sizeof(LONG64));
			const LONG secured = InterlockedExchange(&s_process_entry_output_handle_secured, 0);
			const ULONG_PTR secured_value = static_cast<ULONG_PTR>(InterlockedExchange64(
				reinterpret_cast<volatile LONG64*>(&s_process_entry_output_handle_value), 0));
			s_state.output_handle_value = static_cast<u64>(secured_value);
			if (secured != 1 || secured_value == 0)
			{
				FailLocked("invalid_output_handle", "No unconsumed process-entry output handle was available.");
				return false;
			}
#endif
			if (!GetBoundedEnv("OMEGA_SCENE_TRACE_OUTPUT_HANDLE", &value) ||
				!ParseUnsigned(value, 10, &requested_output_handle) || requested_output_handle == 0)
			{
				FailLocked("invalid_environment", "OMEGA_SCENE_TRACE_OUTPUT_HANDLE must identify the retained output file.");
				return false;
			}
#ifdef _WIN32
			if (requested_output_handle != s_state.output_handle_value)
			{
				FailLocked("invalid_output_handle", "The inherited output was not secured by the process-entry guard.");
				return false;
			}
#else
			s_state.output_handle_value = requested_output_handle;
#endif
			if (!GetBoundedEnv("OMEGA_SCENE_EXPECTED_DISC_CRC", &value) || value.size() != 8 ||
				!ParseUnsigned(value, 16, &s_state.expected_disc_crc) || s_state.expected_disc_crc == 0)
			{
				FailLocked("invalid_environment",
					"OMEGA_SCENE_EXPECTED_DISC_CRC must contain exactly eight hexadecimal digits.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_SCENE_RUNTIME_CONFIG_DIGEST", &value) ||
				!ParseDigest(value, &s_state.runtime_config_digest))
			{
				FailLocked("invalid_environment",
					"OMEGA_SCENE_RUNTIME_CONFIG_DIGEST must contain a nonzero SHA-256 digest.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_SCENE_TRACE_MAX_FRAMES", &value) ||
				!ParseUnsigned(value, 10, &s_state.maximum_frames) ||
				s_state.maximum_frames == 0 || s_state.maximum_frames > MAX_FRAMES)
			{
				FailLocked("invalid_environment", "OMEGA_SCENE_TRACE_MAX_FRAMES must be between 1 and 600.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_SCENE_SPANS", &value) || !ParseSpansLocked(value) ||
				!GetBoundedEnv("OMEGA_SCENE_SPAN_FLAGS", &value) || !ParseSpanFlagsLocked(value))
			{
				FailLocked("invalid_environment", "OMEGA_SCENE_SPANS or OMEGA_SCENE_SPAN_FLAGS is invalid.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_SCENE_SITES", &value) || !ParseSitesLocked(value))
			{
				FailLocked("invalid_environment", "OMEGA_SCENE_SITES is invalid.");
				return false;
			}
			if (s_state.has_alias_context_site &&
				(!GetBoundedEnv("OMEGA_SCENE_CONTEXT_OFFSETS", &value) || !ParseContextOffsetsLocked(value)))
			{
				FailLocked("invalid_environment", "OMEGA_SCENE_CONTEXT_OFFSETS is invalid or missing.");
				return false;
			}

#if !defined(_WIN32) || (!defined(_M_X64) && !defined(_M_AMD64))
			FailLocked("unsupported_host", "The private scene producer requires a Windows x86-64 host build.");
			return false;
#endif
			if (!EmuConfig.Cpu.Recompiler.EnableEE || !IsRetailEeRamMode())
			{
				FailLocked("unsupported_execution_mode", "The private scene producer requires the EE recompiler and retail EE RAM.");
				return false;
			}
			if (!IsRetailPatchMode())
			{
				FailLocked("non_retail_patch_mode", "A required compatibility setting or non-retail patch mode is active.");
				return false;
			}
			if (CBreakPoints::GetNumMemchecks() != 0 || CBreakPoints::GetNumBreakpoints() != 0)
			{
				FailLocked("ordinary_debug_facility_present", "Remove ordinary debugger breakpoints and memchecks before scene tracing.");
				return false;
			}
			if (!InitializeModelLocked())
			{
				FailLocked("invalid_model_configuration", "The bounded scene model rejected the private configuration.");
				return false;
			}
			return true;
		}

		bool ValidateOutputHandleLocked()
		{
#ifdef _WIN32
			if (s_state.output_handle_value > static_cast<u64>(std::numeric_limits<std::uintptr_t>::max()))
				return false;
			HANDLE output = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(s_state.output_handle_value));
			BY_HANDLE_FILE_INFORMATION information = {};
			DWORD flags = 0;
			if (GetFileType(output) != FILE_TYPE_DISK || !GetFileInformationByHandle(output, &information) ||
				!GetHandleInformation(output, &flags))
			{
				return false;
			}
			return (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
			       information.nNumberOfLinks == 1 && information.nFileSizeHigh == 0 && information.nFileSizeLow == 0 &&
			       (flags & HANDLE_FLAG_INHERIT) == 0;
#else
			return false;
#endif
		}

		bool ValidateRuntimeLocked(const bool validate_crc)
		{
			if (!IsRetailEeRamMode() || !EmuConfig.Cpu.Recompiler.EnableEE ||
				VMManager::GetDiscCRC() != s_state.expected_disc_crc || !IsRetailPatchMode() ||
				CBreakPoints::GetNumMemchecks() != 0 || CBreakPoints::GetNumBreakpoints() != 0)
			{
				FailLocked("runtime_identity_changed", "The private scene trace runtime identity or debug state changed.");
				return false;
			}
			if (!validate_crc)
				return true;
			for (const SpanConfig& span : s_state.spans)
			{
				if (span.expected_crc32 != 0 && Crc32(&eeMem->Main[span.base], span.size) != span.expected_crc32)
				{
					FailLocked("span_content_changed", "A privately configured exact scene span did not match its CRC32.");
					return false;
				}
			}
			return true;
		}

		bool BuildRecordJoinIndexLocked()
		{
			// Alias identity is learned only from observed live records. Preparing
			// must not scan a buffer which a savestate may already have released.
			s_state.record_locations_by_join_key.clear();
			return true;
		}

		bool SpanUsesAliasLocked(const u32 span_index)
		{
			return std::any_of(s_state.sites.begin(), s_state.sites.end(), [span_index](const SiteConfig& site) {
				return site.role == SiteRole::CellAliasContext && site.span_index == span_index;
			});
		}

		u64 AliasedRecordPrivateKey(const u32 span_index, const u32 join_key)
		{
			return (static_cast<u64>(span_index) << 32) | join_key;
		}

		void UpdateSubmissionTagLocked()
		{
			const u32 frame = s_state.current_frame.value;
			const u32 record = s_state.current_record.value;
			if (frame == 0 || frame > RECORD_TAG_MASK || record > RECORD_TAG_MASK)
			{
				FailLocked("correlation_token_overflow", "An anonymous scene correlation token exceeded its bounded encoding.");
				return;
			}
			s_submission_tag.store((frame << RECORD_TAG_BITS) | record, std::memory_order_release);
		}

		bool InternRecordLocationLocked(const u32 span_index, const u32 record_index, RecordId* record)
		{
			if (span_index >= s_state.spans.size())
				return false;
			const SpanConfig& span = s_state.spans[span_index];
			if (span.record_stride == 0 || record_index >= span.size / span.record_stride)
				return false;
			PrivateKey private_key{
				0x5245434f52440000ULL | span.model_id.value, record_index + 1ULL};
			if (SpanUsesAliasLocked(span_index))
			{
				if (span.record_stride < 2 * sizeof(u32))
					return false;
				const u32 record_address = span.base + record_index * span.record_stride;
				u32 first = 0;
				u32 second = 0;
				std::memcpy(&first, &eeMem->Main[record_address], sizeof(first));
				std::memcpy(&second, &eeMem->Main[record_address + sizeof(first)], sizeof(second));
				if (first > std::numeric_limits<u16>::max() || second > std::numeric_limits<u16>::max())
					return false;
				const u32 join_key = (first << 16) | second;
				private_key.low = AliasedRecordPrivateKey(span_index, join_key);
				const auto [iterator, inserted] = s_state.record_locations_by_join_key.emplace(
					private_key.low, RecordLocation{span_index, record_index});
				if (!inserted && iterator->second.record_index != record_index)
					return false;
			}
			const auto result = s_state.model->InternRecord(span.model_id,
				private_key, span.record_stride);
			if (!result)
				return false;
			*record = result.value;
			return true;
		}

		bool ResolveRecordLocked(const u32 span_index, const u32 address, const u32 byte_count,
			RecordId* record, u32* record_byte_offset)
		{
			if (span_index >= s_state.spans.size())
				return false;
			const SpanConfig& span = s_state.spans[span_index];
			if (span.record_stride == 0)
				return false;
			const u64 access_end = static_cast<u64>(address) + byte_count;
			const u64 span_end = static_cast<u64>(span.base) + span.size;
			if (address < span.base || access_end > span_end)
				return false;
			const u32 relative = address - span.base;
			const u32 offset = relative % span.record_stride;
			if (byte_count > span.record_stride - offset)
				return false;
			const u32 record_index = relative / span.record_stride;
			if (!InternRecordLocationLocked(span_index, record_index, record))
				return false;
			*record_byte_offset = offset;
			return true;
		}

		bool FindVifSourceLocked(const u32* source, const u32 word_count,
			const SpanConfig** matched_span, u32* relative_offset)
		{
			const uptr source_begin = reinterpret_cast<uptr>(source);
			const u64 byte_count = static_cast<u64>(word_count) * sizeof(u32);
			if (byte_count > std::numeric_limits<uptr>::max() - source_begin)
				return false;
			const uptr source_end = source_begin + static_cast<uptr>(byte_count);
			const uptr ram_begin = reinterpret_cast<uptr>(eeMem->Main);
			for (const SpanConfig& span : s_state.spans)
			{
				if (!span.vif_source)
					continue;
				const uptr span_begin = ram_begin + span.base;
				const uptr span_end = span_begin + span.size;
				if (source_begin >= span_begin && source_end <= span_end)
				{
					*matched_span = &span;
					*relative_offset = static_cast<u32>(source_begin - span_begin);
					return true;
				}
				if (source_begin < span_end && source_end > span_begin)
				{
					FailLocked("vif_source_crossed_boundary",
						"A correlated VIF source crossed a privately configured span boundary.");
					return false;
				}
			}
			return false;
		}

		OmegaSceneTraceModel::PrimitiveKind ToModelPrimitive(const OmegaSceneTrace::PrimitiveKind kind)
		{
			return static_cast<OmegaSceneTraceModel::PrimitiveKind>(static_cast<u8>(kind));
		}

		bool AppendBytes(std::vector<u8>* output, const void* data, const size_t size)
		{
			if (output->size() > MAX_OUTPUT_BYTES || size > MAX_OUTPUT_BYTES - output->size())
				return false;
			const u8* bytes = static_cast<const u8*>(data);
			output->insert(output->end(), bytes, bytes + size);
			return true;
		}

		bool AppendU8(std::vector<u8>* output, const u8 value)
		{
			return AppendBytes(output, &value, sizeof(value));
		}

		bool AppendU32(std::vector<u8>* output, const u32 value)
		{
			const std::array<u8, 4> bytes = {
				static_cast<u8>(value), static_cast<u8>(value >> 8),
				static_cast<u8>(value >> 16), static_cast<u8>(value >> 24)};
			return AppendBytes(output, bytes.data(), bytes.size());
		}

		bool AppendU64(std::vector<u8>* output, const u64 value)
		{
			return AppendU32(output, static_cast<u32>(value)) && AppendU32(output, static_cast<u32>(value >> 32));
		}

		bool AppendDouble(std::vector<u8>* output, const double value)
		{
			u64 bits = 0;
			static_assert(sizeof(bits) == sizeof(value));
			std::memcpy(&bits, &value, sizeof(bits));
			return AppendU64(output, bits);
		}

		bool AppendRange(std::vector<u8>* output, const OptionalRange& range)
		{
			return AppendU8(output, range.present ? 1 : 0) && AppendDouble(output, range.minimum) &&
			       AppendDouble(output, range.maximum);
		}

		bool AppendExtrema(std::vector<u8>* output, const DerivedExtrema& extrema)
		{
			return AppendU8(output, static_cast<u8>(extrema.texture_kind)) &&
			       AppendRange(output, extrema.x) && AppendRange(output, extrema.y) &&
			       AppendRange(output, extrema.depth) && AppendRange(output, extrema.texture_first) &&
			       AppendRange(output, extrema.texture_second) && AppendRange(output, extrema.texture_q);
		}

		template <typename T>
		bool AppendCount(std::vector<u8>* output, const std::vector<T>& values)
		{
			return values.size() <= std::numeric_limits<u32>::max() && AppendU32(output, static_cast<u32>(values.size()));
		}

		bool SerializeModelLocked(std::vector<u8>* output)
		{
			const Model& model = *s_state.model;
			if (!AppendBytes(output, PART_MAGIC.data(), PART_MAGIC.size()) || !AppendU32(output, 1) ||
				!AppendBytes(output, s_state.runtime_config_digest.data(), s_state.runtime_config_digest.size()))
			{
				return false;
			}

			if (!AppendCount(output, model.Frames()) || !AppendCount(output, model.Spans()) ||
				!AppendCount(output, model.EeSites()) || !AppendCount(output, model.Records()) ||
				!AppendCount(output, model.CameraComponents()) || !AppendCount(output, model.VifDestinationExtents()) ||
				!AppendCount(output, model.InlRows()) || !AppendCount(output, model.VifRows()) ||
				!AppendCount(output, model.CameraSamples()) || !AppendCount(output, model.GsStateKeys()) ||
				!AppendCount(output, model.Draws()) || !AppendCount(output, model.Edges()))
			{
				return false;
			}

			for (const FrameDescriptor& row : model.Frames())
				if (!AppendU32(output, row.id.value))
					return false;
			for (const SpanDescriptor& row : model.Spans())
				if (!AppendU32(output, row.id.value))
					return false;
			for (const EeSiteDescriptor& row : model.EeSites())
				if (!AppendU32(output, row.id.value) || !AppendU32(output, row.span.value) ||
					!AppendU32(output, row.access_width_bytes))
					return false;
			for (const RecordDescriptor& row : model.Records())
				if (!AppendU32(output, row.id.value) || !AppendU32(output, row.span.value) ||
					!AppendU32(output, row.byte_size))
					return false;
			for (const CameraComponentDescriptor& row : model.CameraComponents())
				if (!AppendU32(output, row.id.value))
					return false;
			for (const VifDestinationExtentDescriptor& row : model.VifDestinationExtents())
				if (!AppendU32(output, row.id.value))
					return false;
			for (const InlObservationRow& row : model.InlRows())
			{
				if (!AppendU32(output, row.frame.value) || !AppendU32(output, row.site.value) ||
					!AppendU32(output, row.record.value) || !AppendU32(output, row.record_byte_offset) ||
					!AppendU32(output, row.access_width_bytes) || !AppendU64(output, row.occurrences))
					return false;
			}
			for (const VifMetadataRow& row : model.VifRows())
			{
				const VifMetadata& metadata = row.metadata;
				if (!AppendU32(output, row.frame.value) || !AppendU32(output, row.record.value) ||
					!AppendU32(output, metadata.source_relative_byte_offset) ||
					!AppendU32(output, metadata.source_word_count) ||
					!AppendU32(output, metadata.remaining_output_element_count_before) ||
					!AppendU32(output, metadata.buffered_prefix_bytes) ||
					!AppendU32(output, metadata.destination_extent.value) ||
					!AppendU8(output, static_cast<u8>(metadata.mode)) ||
					!AppendU32(output, metadata.cycle_cl) || !AppendU32(output, metadata.cycle_wl) ||
					!AppendU8(output, static_cast<u8>(metadata.cycle_class)) ||
					!AppendU8(output, metadata.components_per_element) ||
					!AppendU8(output, metadata.bits_per_component) ||
					!AppendU8(output, metadata.masked ? 1 : 0) ||
					!AppendU8(output, metadata.unsigned_values ? 1 : 0) || !AppendU64(output, row.occurrences))
					return false;
			}
			for (const CameraSample& row : model.CameraSamples())
			{
				u32 bits = 0;
				std::memcpy(&bits, &row.value, sizeof(bits));
				if (!AppendU32(output, row.frame.value) || !AppendU32(output, row.component.value) ||
					!AppendU32(output, bits))
					return false;
			}
			for (const GsStateDescriptor& row : model.GsStateKeys())
				if (!AppendU32(output, row.id.value))
					return false;
			for (const DrawSummary& row : model.Draws())
			{
				if (!AppendU32(output, row.id.value) || !AppendU32(output, row.frame.value) ||
					!AppendU32(output, row.state.value) || !AppendU8(output, static_cast<u8>(row.disposition)) ||
					!AppendU64(output, row.index_count) ||
					!AppendU64(output, row.unique_referenced_vertex_count))
					return false;
				for (const u64 count : row.primitive_counts)
					if (!AppendU64(output, count))
						return false;
				if (!AppendExtrema(output, row.extrema))
					return false;
			}
			for (const MembershipEdge& row : model.Edges())
				if (!AppendU32(output, row.record.value) || !AppendU32(output, row.draw.value))
					return false;

			return !output->empty() && output->size() <= MAX_OUTPUT_BYTES;
		}

		bool WriteRetainedOutputHandle(u64* handle_value, const std::span<const u8> bytes)
		{
			if (!handle_value || *handle_value == 0 || bytes.empty())
				return false;
#ifdef _WIN32
			HANDLE file = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(*handle_value));
			*handle_value = 0;
			BY_HANDLE_FILE_INFORMATION before = {};
			bool success = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &before) &&
			               (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
			               before.nNumberOfLinks == 1 && before.nFileSizeHigh == 0 && before.nFileSizeLow == 0;
			size_t offset = 0;
			while (success && offset < bytes.size())
			{
				const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset,
					std::numeric_limits<DWORD>::max()));
				DWORD written = 0;
				if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr) || written != chunk)
					success = false;
				offset += written;
			}
			if (success && !FlushFileBuffers(file))
				success = false;
			BY_HANDLE_FILE_INFORMATION after = {};
			if (success)
			{
				const u64 expected_size = static_cast<u64>(bytes.size());
				success = GetFileInformationByHandle(file, &after) && after.nNumberOfLinks == 1 &&
				          after.dwVolumeSerialNumber == before.dwVolumeSerialNumber &&
				          after.nFileIndexHigh == before.nFileIndexHigh && after.nFileIndexLow == before.nFileIndexLow &&
				          ((static_cast<u64>(after.nFileSizeHigh) << 32) | after.nFileSizeLow) == expected_size;
			}
			if (!CloseHandle(file))
				success = false;
			return success;
#else
			*handle_value = 0;
			return false;
#endif
		}

		void ScrubStateLocked()
		{
#ifdef _WIN32
			if (s_state.output_handle_value != 0)
			{
				CloseHandle(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(s_state.output_handle_value)));
				s_state.output_handle_value = 0;
			}
#endif
			for (SpanConfig& span : s_state.spans)
				SecureWipeMemory(&span, sizeof(span));
			for (SiteConfig& site : s_state.sites)
				SecureWipeMemory(&site, sizeof(site));
			s_state.spans.clear();
			s_state.sites.clear();
			while (!s_state.site_indices_by_pc.empty())
			{
				auto node = s_state.site_indices_by_pc.extract(s_state.site_indices_by_pc.begin());
				SecureWipeMemory(&node.key(), sizeof(node.key()));
				SecureWipeMemory(&node.mapped(), sizeof(node.mapped()));
			}
			while (!s_state.record_locations_by_join_key.empty())
			{
				auto node = s_state.record_locations_by_join_key.extract(
					s_state.record_locations_by_join_key.begin());
				SecureWipeMemory(&node.key(), sizeof(node.key()));
				SecureWipeMemory(&node.mapped(), sizeof(node.mapped()));
			}
			SecureWipeMemory(s_state.private_vertex_tags.data(),
				s_state.private_vertex_tags.size() * sizeof(s_state.private_vertex_tags.front()));
			s_state.private_vertex_tags.clear();
			SecureWipeMemory(s_state.private_draw_vertex_generation.data(),
				s_state.private_draw_vertex_generation.size() *
					sizeof(s_state.private_draw_vertex_generation.front()));
			s_state.private_draw_vertex_generation.clear();
			s_state.private_draw_generation = 0;
			s_state.private_draw_has_content = false;
			std::fill(s_state.failure_reason.begin(), s_state.failure_reason.end(), '\0');
			s_state.model.reset();
			State finalized;
			finalized.phase = Phase::Finalized;
			s_state = std::move(finalized);
		}
	} // namespace

	bool IsRequested()
	{
		std::string_view value;
		return GetBoundedEnv("OMEGA_SCENE_TRACE", &value) && value == "1";
	}

	bool IsCpuArmed()
	{
		return s_cpu_armed.load(std::memory_order_acquire);
	}

	bool IsGsArmed()
	{
		return s_gs_armed.load(std::memory_order_acquire);
	}

	bool WantsEeAccessSite(const u32 guest_pc)
	{
		if (!IsCpuArmed())
			return false;
		std::lock_guard lock(s_mutex);
		return s_state.phase == Phase::Armed &&
		       s_state.site_indices_by_pc.find(guest_pc) != s_state.site_indices_by_pc.end();
	}

	void OnSavestateLoadStarted()
	{
		if (!IsRequested())
			return;
		s_cpu_armed.store(false, std::memory_order_release);
		s_gs_armed.store(false, std::memory_order_release);
		s_submission_tag.store(0, std::memory_order_release);
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
			{
				s_state = {};
				s_shutdown_requested.store(false, std::memory_order_release);
				if (ParseConfigurationLocked())
					s_state.phase = Phase::Loading;
			}
			else if (s_state.phase != Phase::Failed)
			{
				FailLocked("unexpected_savestate_reload", "A second savestate load interrupted the private scene trace.");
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
				FailLocked("savestate_load_failed", "The required scene-trace savestate did not load.");
			request_shutdown = s_state.phase == Phase::Failed;
		}
		if (request_shutdown)
			RequestShutdown();
	}

	bool PrepareAfterSavestateLoad()
	{
		s_cpu_armed.store(false, std::memory_order_release);
		s_gs_armed.store(false, std::memory_order_release);
		if (!IsRequested())
			return true;
		std::lock_guard lock(s_mutex);
		if (s_state.phase != Phase::Loading || !ValidateOutputHandleLocked() || !ValidateRuntimeLocked(true) ||
			!BuildRecordJoinIndexLocked() || !s_state.model || !s_state.model->Prepare())
		{
			if (s_state.phase != Phase::Failed)
				FailLocked("invalid_lifecycle", "The private scene producer could not prepare after savestate load.");
			return false;
		}
		s_state.phase = Phase::Prepared;
		return true;
	}

	bool CommitPreparedArm()
	{
		if (!IsRequested())
			return true;
		bool request_shutdown = false;
		bool committed = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Prepared || !s_state.model || !s_state.model->Commit())
			{
				if (s_state.phase != Phase::Failed)
					FailLocked("invalid_lifecycle", "The coordinated scene arm was committed outside its prepared lifecycle.");
				request_shutdown = s_state.phase == Phase::Failed;
			}
			else
			{
				const auto frame = s_state.model->BeginFrame();
				if (!frame)
				{
					FailLocked("model_rejected_frame", "The scene model rejected its initial frame.");
					request_shutdown = true;
				}
				else
				{
					s_state.current_frame = frame.value;
					s_state.phase = Phase::Armed;
					UpdateSubmissionTagLocked();
					if (s_state.phase != Phase::Failed)
					{
						s_cpu_armed.store(true, std::memory_order_release);
						s_gs_armed.store(true, std::memory_order_release);
						committed = true;
					}
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
		if (committed)
			Console.WriteLn("[OmegaSceneTrace] Armed one bounded private scene trace.");
		return committed;
	}

	void AbortSavestateArm()
	{
		if (!IsRequested())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
				return;
			if (s_state.phase != Phase::Failed)
				FailLocked("savestate_load_failed", "The coordinated Omega savestate transaction did not complete.");
			request_shutdown = s_state.phase == Phase::Failed;
		}
		if (request_shutdown)
			RequestShutdown();
	}

	bool RequireArmedAfterBoot()
	{
		if (!IsRequested() || (IsCpuArmed() && IsGsArmed()))
			return true;
		std::lock_guard lock(s_mutex);
		if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
		{
			s_state = {};
			s_shutdown_requested.store(false, std::memory_order_release);
			if (ParseConfigurationLocked())
				FailLocked("savestate_required", "Scene tracing requires an initial savestate.");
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
				FailLocked("vm_reset_started", "A VM reset interrupted and discarded the private scene trace.");
			request_shutdown = s_state.phase == Phase::Failed;
		}
		if (request_shutdown)
			RequestShutdown();
	}

	u32 RegisterEeAccessSite(const u32 guest_pc, const u32 width, const bool store)
	{
		if (!IsCpuArmed())
			return 0;
		bool request_shutdown = false;
		u32 token = 0;
		{
			std::lock_guard lock(s_mutex);
			const auto found = s_state.site_indices_by_pc.find(guest_pc);
			if (s_state.phase != Phase::Armed || found == s_state.site_indices_by_pc.end())
				return 0;
			const SiteConfig& site = s_state.sites[found->second];
			if (site.width != width || site.store != store)
			{
				FailLocked("configured_site_mismatch", "A configured scene site compiled with a different access form.");
				request_shutdown = true;
			}
			else
			{
				token = found->second + 1;
			}
		}
		if (request_shutdown)
			RequestShutdown();
		return token;
	}

	void OnEeAccess(const u32 standardized_address, const u32 opaque_site_token)
	{
		if (!IsCpuArmed() || opaque_site_token == 0)
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			const u32 index = opaque_site_token - 1;
			if (s_state.phase != Phase::Armed)
				return;
			if (index >= s_state.sites.size())
			{
				FailLocked("invalid_site_token", "A scene observer received an invalid anonymous site token.");
				request_shutdown = true;
			}
			else
			{
				const SiteConfig& site = s_state.sites[index];
				const SpanConfig& span = s_state.spans[site.span_index];
				RecordId record;
				u32 record_offset = 0;
				switch (site.role)
				{
					case SiteRole::InlRead:
						if (!ResolveRecordLocked(site.span_index, standardized_address, site.width, &record, &record_offset) ||
							!s_state.model->ObserveInl(s_state.current_frame, site.model_id, record, record_offset))
						{
							FailLocked("record_observation_rejected", "An INL observation was outside its bounded record model.");
							request_shutdown = true;
						}
						else
						{
							s_state.current_record = record;
							UpdateSubmissionTagLocked();
							request_shutdown = s_state.phase == Phase::Failed;
						}
						break;

					case SiteRole::CellContext:
					{
						const u64 access_end = static_cast<u64>(standardized_address) + sizeof(u32);
						if (access_end > RETAIL_EE_RAM_BYTES)
						{
							FailLocked("context_access_out_of_range", "A context observer read outside retail EE RAM.");
							request_shutdown = true;
							break;
						}
						u32 raw_pointer = 0;
						std::memcpy(&raw_pointer, &eeMem->Main[standardized_address], sizeof(raw_pointer));
						if (raw_pointer == 0)
						{
							s_state.current_record = {};
							UpdateSubmissionTagLocked();
							break;
						}
						const u32 record_address = standardizeBreakpointAddress(raw_pointer);
						if (!ResolveRecordLocked(site.span_index, record_address, 1, &record, &record_offset))
						{
							FailLocked("context_record_unresolved",
								"A scene context value did not identify a configured anonymous record.");
							request_shutdown = true;
							break;
						}
						s_state.current_record = record;
						UpdateSubmissionTagLocked();
						request_shutdown = s_state.phase == Phase::Failed;
						break;
					}

					case SiteRole::CellAliasContext:
					{
						if (standardized_address < s_state.context_access_offset)
						{
							FailLocked("context_access_out_of_range", "A context observer could not derive its bounded object base.");
							request_shutdown = true;
							break;
						}
						const u32 object_base = standardized_address - s_state.context_access_offset;
						const u64 join_address = static_cast<u64>(object_base) + s_state.context_join_key_offset;
						if (join_address + sizeof(u32) > RETAIL_EE_RAM_BYTES)
						{
							FailLocked("context_access_out_of_range", "A context observer key was outside retail EE RAM.");
							request_shutdown = true;
							break;
						}
						u32 join_key = 0;
						std::memcpy(&join_key, &eeMem->Main[static_cast<u32>(join_address)], sizeof(join_key));
						const u64 private_alias_key = AliasedRecordPrivateKey(site.span_index, join_key);
						const auto location = s_state.record_locations_by_join_key.find(private_alias_key);
						if (location != s_state.record_locations_by_join_key.end())
						{
							if (!InternRecordLocationLocked(location->second.span_index,
									location->second.record_index, &record))
							{
								FailLocked("context_record_unresolved",
									"A learned scene alias no longer identified its anonymous record.");
								request_shutdown = true;
								break;
							}
						}
						else
						{
							const auto anonymous = s_state.model->InternRecord(span.model_id,
								PrivateKey{0x5245434f52440000ULL | span.model_id.value, private_alias_key},
								span.record_stride);
							if (!anonymous)
							{
								FailLocked("context_record_unresolved",
									"A scene object key could not allocate a bounded anonymous record.");
								request_shutdown = true;
								break;
							}
							record = anonymous.value;
						}
						if (!record)
						{
							FailLocked("context_record_unresolved", "A scene object key did not identify a configured anonymous record.");
							request_shutdown = true;
							break;
						}
						s_state.current_record = record;
						UpdateSubmissionTagLocked();
						request_shutdown = s_state.phase == Phase::Failed;
						break;
					}

					case SiteRole::CellClear:
						s_state.current_record = {};
						UpdateSubmissionTagLocked();
						request_shutdown = s_state.phase == Phase::Failed;
						break;

					case SiteRole::CameraF32:
					{
						const u64 access_end = static_cast<u64>(standardized_address) + site.width;
						const u64 span_end = static_cast<u64>(span.base) + span.size;
						if (standardized_address >= span_end || access_end <= span.base)
							break;
						if (standardized_address < span.base || access_end > span_end)
						{
							FailLocked("camera_access_crossed_boundary", "A camera observer crossed its configured exact span.");
							request_shutdown = true;
							break;
						}
						for (u32 component_index = 0; component_index < site.camera_component_count; component_index++)
						{
							float value = 0.0f;
							std::memcpy(&value,
								&eeMem->Main[standardized_address + component_index * sizeof(float)], sizeof(value));
							if (!std::isfinite(value) || !s_state.model->ObserveCamera(s_state.current_frame,
															 site.camera_components[component_index], value))
							{
								FailLocked("camera_observation_rejected",
									"A camera observation was non-finite or conflicted within a frame.");
								request_shutdown = true;
								break;
							}
						}
						break;
					}
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnUnsupportedEeAccess(const u32 guest_pc)
	{
		if (!IsCpuArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase == Phase::Armed &&
				s_state.site_indices_by_pc.find(guest_pc) != s_state.site_indices_by_pc.end())
			{
				FailLocked("configured_site_mismatch", "A configured scene site used an unsupported access form.");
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
				FailLocked("ordinary_memcheck_present", "An ordinary debugger memcheck was enabled during scene tracing.");
				request_shutdown = true;
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnVif1Unpack(const Vif1UnpackSample& sample)
	{
		if (!IsCpuArmed() || !sample.source || sample.source_word_count == 0)
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Armed || !s_state.current_record)
				return;
			const SpanConfig* span = nullptr;
			u32 source_offset = 0;
			const bool matched = FindVifSourceLocked(sample.source, sample.source_word_count, &span, &source_offset);
			request_shutdown = !matched && s_state.phase == Phase::Failed;
			if (matched)
			{
				const u32 normalized_remaining = sample.remaining_output_element_count_before == 0 ?
				                                     256 :
				                                     sample.remaining_output_element_count_before;
				if (!span || sample.cl > 256 || sample.wl > 256 ||
					sample.mode > 2 || sample.buffered_prefix_bytes > 15 || sample.vn > 3 || sample.vl > 3 ||
					(sample.vl == 3 && sample.vn != 3))
				{
					FailLocked("vif_metadata_invalid", "A correlated VIF1 unpack produced invalid bounded metadata.");
					request_shutdown = true;
				}
				else
				{
					const auto destination = s_state.model->InternVifDestinationExtent(
						PrivateKey{0x5649464445535400ULL, sample.vu_destination});
					if (!destination)
					{
						FailLocked("vif_destination_rejected", "The scene model rejected a VIF destination extent.");
						request_shutdown = true;
					}
					else
					{
						constexpr std::array<u8, 4> BITS_PER_COMPONENT = {32, 16, 8, 5};
						VifMetadata metadata;
						metadata.source_relative_byte_offset = source_offset;
						metadata.source_word_count = sample.source_word_count;
						metadata.remaining_output_element_count_before = normalized_remaining;
						metadata.buffered_prefix_bytes = sample.buffered_prefix_bytes;
						metadata.destination_extent = destination.value;
						metadata.mode = static_cast<VifMode>(sample.mode);
						metadata.cycle_cl = sample.cl;
						metadata.cycle_wl = sample.wl;
						metadata.cycle_class = sample.fill ? VifCycleClass::Fill :
						                                     (sample.wl < sample.cl ? VifCycleClass::Skip : VifCycleClass::Contiguous);
						metadata.components_per_element = sample.vn + 1;
						metadata.bits_per_component = BITS_PER_COMPONENT[sample.vl];
						metadata.masked = sample.masked;
						metadata.unsigned_values = sample.unsigned_values;
						if (!s_state.model->ObserveVifMetadata(
								s_state.current_frame, s_state.current_record, metadata))
						{
							FailLocked("vif_observation_rejected", "The scene model rejected correlated VIF metadata.");
							request_shutdown = true;
						}
					}
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnCpuVSync()
	{
		if (!IsCpuArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Armed)
				return;
			if (!ValidateRuntimeLocked(false))
			{
				request_shutdown = true;
			}
			else if (s_state.current_frame.value >= s_state.maximum_frames)
			{
				if (!s_state.model->CloseCpu())
					FailLocked("model_cpu_close_rejected", "The scene model rejected its bounded CPU closure.");
				else
				{
					s_state.phase = Phase::CpuClosed;
					s_cpu_armed.store(false, std::memory_order_release);
				}
				request_shutdown = true;
			}
			else
			{
				const auto frame = s_state.model->BeginFrame();
				if (!frame)
				{
					FailLocked("model_frame_rejected", "The scene model rejected a bounded frame transition.");
					request_shutdown = true;
				}
				else
				{
					s_state.current_frame = frame.value;
					UpdateSubmissionTagLocked();
					request_shutdown = s_state.phase == Phase::Failed;
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	u32 CurrentSubmissionTag()
	{
		return IsGsArmed() ? s_submission_tag.load(std::memory_order_acquire) : 0;
	}

	void OnGsSubmissionTag(const u32 anonymous_record_tag)
	{
		if (!IsGsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Armed && s_state.phase != Phase::CpuClosed)
				return;
			if (s_state.gs_submission_open)
			{
				if (!s_state.model->EndGsSubmission())
				{
					FailLocked("model_submission_end_rejected", "The scene model rejected a GS submission boundary.");
					request_shutdown = true;
				}
				s_state.gs_submission_open = false;
			}
			if (!request_shutdown)
			{
				const FrameId frame{anonymous_record_tag >> RECORD_TAG_BITS};
				const RecordId record{anonymous_record_tag & RECORD_TAG_MASK};
				const Status status = record ? s_state.model->BeginGsSubmission(frame, record) :
				                               s_state.model->BeginUntaggedGsSubmission(frame);
				if (!status)
				{
					FailLocked("model_submission_begin_rejected", "The scene model rejected an anonymous GS packet tag.");
					request_shutdown = true;
				}
				else
				{
					s_state.gs_submission_open = true;
					s_state.gs_submission_tag = anonymous_record_tag;
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnGsVertexAccepted(const u32 private_buffer_index, const u32 private_vertex_index)
	{
		if (!IsGsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			const bool valid_slot = private_buffer_index < MAX_GS_VERTEX_BUFFERS &&
				private_vertex_index < MAX_GS_VERTEX_INDICES &&
				s_state.private_vertex_tags.size() ==
					static_cast<size_t>(MAX_GS_VERTEX_BUFFERS) * MAX_GS_VERTEX_INDICES;
			if ((s_state.phase != Phase::Armed && s_state.phase != Phase::CpuClosed) ||
				!s_state.gs_submission_open || s_state.gs_submission_tag == 0 || !valid_slot)
			{
				if (s_state.phase == Phase::Armed || s_state.phase == Phase::CpuClosed)
				{
					FailLocked("invalid_gs_vertex_tag", "A GS vertex could not retain its bounded anonymous packet tag.");
					request_shutdown = true;
				}
			}
			else
			{
				const size_t slot = static_cast<size_t>(private_buffer_index) * MAX_GS_VERTEX_INDICES +
					private_vertex_index;
				s_state.private_vertex_tags[slot] = s_state.gs_submission_tag;
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnGsVertexCopied(const u32 source_buffer_index, const u32 source_vertex_index,
		const u32 destination_buffer_index, const u32 destination_vertex_index)
	{
		if (!IsGsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			const bool valid_slots = source_buffer_index < MAX_GS_VERTEX_BUFFERS &&
				destination_buffer_index < MAX_GS_VERTEX_BUFFERS && source_vertex_index < MAX_GS_VERTEX_INDICES &&
				destination_vertex_index < MAX_GS_VERTEX_INDICES &&
				s_state.private_vertex_tags.size() ==
					static_cast<size_t>(MAX_GS_VERTEX_BUFFERS) * MAX_GS_VERTEX_INDICES;
			if ((s_state.phase != Phase::Armed && s_state.phase != Phase::CpuClosed) ||
				!s_state.gs_submission_open || !valid_slots)
			{
				if (s_state.phase == Phase::Armed || s_state.phase == Phase::CpuClosed)
				{
					FailLocked("invalid_gs_vertex_copy", "A copied GS vertex exceeded its bounded tag table.");
					request_shutdown = true;
				}
			}
			else
			{
				const size_t source_slot = static_cast<size_t>(source_buffer_index) * MAX_GS_VERTEX_INDICES +
					source_vertex_index;
				const size_t destination_slot =
					static_cast<size_t>(destination_buffer_index) * MAX_GS_VERTEX_INDICES + destination_vertex_index;
				const u32 source_tag = s_state.private_vertex_tags[source_slot];
				if (source_tag == 0)
				{
					FailLocked("missing_gs_vertex_tag", "A copied GS vertex had no anonymous packet tag.");
					request_shutdown = true;
				}
				else
				{
					s_state.private_vertex_tags[destination_slot] = source_tag;
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnGsPrimitive(const GsPrimitiveSample& sample)
	{
		if (!IsGsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if ((s_state.phase != Phase::Armed && s_state.phase != Phase::CpuClosed) || !s_state.gs_submission_open)
			{
				if (s_state.phase == Phase::Armed || s_state.phase == Phase::CpuClosed)
				{
					FailLocked("missing_submission_tag", "A GS primitive arrived without its anonymous packet tag.");
					request_shutdown = true;
				}
			}
			else if (!sample.finite || sample.index_count == 0 ||
					 sample.index_count > sample.private_referenced_vertices.size() ||
					 sample.private_vertex_buffer_index >= MAX_GS_VERTEX_BUFFERS ||
					 static_cast<u8>(sample.kind) > static_cast<u8>(OmegaSceneTrace::PrimitiveKind::Sprite))
			{
				FailLocked("invalid_primitive_sample", "A GS primitive sample exceeded its bounded representation.");
				request_shutdown = true;
			}
			else
			{
				// sample.index_count is bounded to private_referenced_vertices.size()
				// (checked above), which is exactly MAX_PRIMITIVE_INDEX_COUNT (3), so
				// a fixed-capacity linear scan is both allocation-free and cheaper
				// than a std::set for this size.
				std::array<u32, MAX_PRIMITIVE_INDEX_COUNT> local_unique_vertices{};
				u32 local_unique_count = 0;
				for (u32 index = 0; index < sample.index_count; index++)
				{
					const u32 value = sample.private_referenced_vertices[index];
					bool already_seen = false;
					for (u32 scan = 0; scan < local_unique_count; scan++)
					{
						if (local_unique_vertices[scan] == value)
						{
							already_seen = true;
							break;
						}
					}
					if (!already_seen)
						local_unique_vertices[local_unique_count++] = value;
				}
				if (local_unique_count != sample.unique_referenced_vertex_count)
				{
					FailLocked("invalid_primitive_sample",
						"A GS primitive sample reported an inconsistent local unique-reference count.");
					request_shutdown = true;
				}
			}
			if (!request_shutdown && (s_state.phase == Phase::Armed || s_state.phase == Phase::CpuClosed) &&
				s_state.gs_submission_open)
			{
				PrimitiveSample model_sample;
				model_sample.kind = ToModelPrimitive(sample.kind);
				model_sample.completed_primitives = 1;
				model_sample.index_count = sample.index_count;
				for (u32 index = 0; index < sample.index_count; index++)
				{
					const u32 private_vertex_index = sample.private_referenced_vertices[index];
					const size_t slot = static_cast<size_t>(sample.private_vertex_buffer_index) *
						MAX_GS_VERTEX_INDICES + private_vertex_index;
					if (private_vertex_index >= MAX_GS_VERTEX_INDICES ||
						s_state.private_vertex_tags.size() <= slot || s_state.private_vertex_tags[slot] == 0 ||
						s_state.private_draw_vertex_generation.size() != s_state.private_vertex_tags.size())
					{
						FailLocked("missing_gs_vertex_tag", "A completed GS primitive referenced an untagged vertex.");
						request_shutdown = true;
						break;
					}
					const u32 contributor_tag = s_state.private_vertex_tags[slot];
					if ((contributor_tag >> RECORD_TAG_BITS) != (s_state.gs_submission_tag >> RECORD_TAG_BITS))
					{
						FailLocked("cross_frame_primitive", "A GS primitive crossed the bounded scene frame boundary.");
						request_shutdown = true;
						break;
					}
					model_sample.contributor_tags[index] = RecordId{contributor_tag & RECORD_TAG_MASK};
					// Preallocated generation-tagged membership check in place of a
					// per-draw std::set<u64>: slot is "already in this draw" iff it
					// already carries the live generation stamp. Zero heap traffic.
					const bool already_in_draw =
						s_state.private_draw_vertex_generation[slot] == s_state.private_draw_generation;
					if (!already_in_draw)
						s_state.private_draw_vertex_generation[slot] = s_state.private_draw_generation;
					model_sample.newly_unique_referenced_vertices += already_in_draw ? 0U : 1U;
				}
				model_sample.extrema.x = {
					true, static_cast<double>(sample.minimum_x), static_cast<double>(sample.maximum_x)};
				model_sample.extrema.y = {
					true, static_cast<double>(sample.minimum_y), static_cast<double>(sample.maximum_y)};
				model_sample.extrema.depth = {
					true, static_cast<double>(sample.minimum_z), static_cast<double>(sample.maximum_z)};
				if (sample.texture_coordinates == TextureCoordinateKind::Stq)
				{
					model_sample.extrema.texture_kind = OmegaSceneTraceModel::TextureCoordinateKind::STQ;
					model_sample.extrema.texture_first = {true, sample.minimum_s, sample.maximum_s};
					model_sample.extrema.texture_second = {true, sample.minimum_t, sample.maximum_t};
					model_sample.extrema.texture_q = {true, sample.minimum_q, sample.maximum_q};
				}
				else if (sample.texture_coordinates == TextureCoordinateKind::Uv)
				{
					model_sample.extrema.texture_kind = OmegaSceneTraceModel::TextureCoordinateKind::UV;
					model_sample.extrema.texture_first = {true, sample.minimum_s, sample.maximum_s};
					model_sample.extrema.texture_second = {true, sample.minimum_t, sample.maximum_t};
				}
				if (!request_shutdown)
				{
					if (!s_state.model->AccumulatePrimitive(model_sample))
					{
						FailLocked("model_primitive_rejected", "The scene model rejected a derived GS primitive sample.");
						request_shutdown = true;
					}
					else
					{
						s_state.private_draw_has_content = true;
					}
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnGsDraw(const bool submitted, const u64 private_state_key)
	{
		if (!IsGsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if ((s_state.phase != Phase::Armed && s_state.phase != Phase::CpuClosed) || !s_state.gs_submission_open)
				return;
			const auto state = s_state.model->InternGsStateKey(
				PrivateKey{0x4753535441544500ULL, private_state_key});
			if (!state || !s_state.model->FinalizeGsDraw(state.value,
							  submitted ? DrawDisposition::Submitted : DrawDisposition::SkippedByGsState))
			{
				FailLocked("model_draw_rejected", "The scene model rejected a derived GS draw summary.");
				request_shutdown = true;
			}
			// Advancing the generation retires every private_draw_vertex_generation
			// entry written for this draw in O(1), with no array clear/reallocation.
			s_state.private_draw_generation++;
			s_state.private_draw_has_content = false;
		}
		if (request_shutdown)
			RequestShutdown();
	}

	bool NeedsGsBoundaryFlush()
	{
		if (!IsGsArmed())
			return false;
		std::lock_guard lock(s_mutex);
		return (s_state.phase == Phase::Armed || s_state.phase == Phase::CpuClosed) &&
		       s_state.private_draw_has_content;
	}

	void OnGsVSync()
	{
		if (!IsGsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Armed && s_state.phase != Phase::CpuClosed)
				return;
			if (s_state.private_draw_has_content)
			{
				FailLocked("pending_draw_at_vsync", "A derived GS draw remained pending after the VSYNC flush.");
				request_shutdown = true;
			}
			else if (s_state.gs_submission_open)
			{
				if (!s_state.model->EndGsSubmission())
				{
					FailLocked("model_submission_end_rejected", "The scene model rejected the GS VSYNC boundary.");
					request_shutdown = true;
				}
				s_state.gs_submission_open = false;
				s_state.gs_submission_tag = 0;
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnGsSoftReset()
	{
		if (!IsGsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase == Phase::Armed || s_state.phase == Phase::CpuClosed)
			{
				FailLocked("gs_soft_reset", "A GS soft reset interrupted and discarded the private scene trace.");
				request_shutdown = true;
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void Shutdown()
	{
		s_cpu_armed.store(false, std::memory_order_release);
		s_gs_armed.store(false, std::memory_order_release);
		s_submission_tag.store(0, std::memory_order_release);
		std::lock_guard lock(s_mutex);
		if (s_state.phase == Phase::Disabled || s_state.phase == Phase::Finalized)
			return;
		if (s_state.phase != Phase::CpuClosed || !s_state.model)
		{
			if (s_state.phase != Phase::Failed)
				FailLocked("capture_interrupted", "The scene trace ended before its bounded CPU stopping condition.");
			ScrubStateLocked();
			return;
		}
		if (s_state.gs_submission_open)
		{
			if (!s_state.model->EndGsSubmission())
				FailLocked("model_submission_end_rejected", "The scene model rejected its final GS submission boundary.");
			s_state.gs_submission_open = false;
			s_state.gs_submission_tag = 0;
		}
		if (s_state.phase != Phase::Failed && (s_state.private_draw_has_content ||
												  !ValidateRuntimeLocked(true) || !s_state.model->CloseGs()))
		{
			if (s_state.phase != Phase::Failed)
				FailLocked("model_gs_close_rejected", "The scene model rejected its drained GS closure.");
		}
		if (s_state.phase == Phase::Failed)
		{
			ScrubStateLocked();
			return;
		}

		std::vector<u8> output;
		output.reserve(64 * 1024);
		if (!SerializeModelLocked(&output) || !WriteRetainedOutputHandle(&s_state.output_handle_value, output))
		{
			std::fill(output.begin(), output.end(), 0);
			FailLocked("private_publish_failed", "The private scene fragment could not be written through its retained handle.");
			ScrubStateLocked();
			return;
		}
		std::fill(output.begin(), output.end(), 0);
		Console.WriteLn("[OmegaSceneTrace] Private bounded scene evidence finalized.");
		ScrubStateLocked();
	}
} // namespace OmegaSceneTrace
