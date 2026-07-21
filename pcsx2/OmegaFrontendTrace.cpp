// SPDX-License-Identifier: GPL-3.0+

#include "OmegaFrontendTrace.h"

#include "Config.h"
#include "DebugTools/Breakpoints.h"
#include "Host.h"
#include "Patch.h"
#include "Recording/InputRecording.h"
#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadBase.h"
#include "VMManager.h"

#include "common/Console.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#endif

namespace OmegaFrontendTrace
{
	namespace
	{
		constexpr size_t SCENARIO_COUNT = 5;
		constexpr size_t TRIAL_COUNT = 2;
		constexpr size_t EVENT_CLASS_COUNT = 5;
		constexpr size_t RESOURCE_CLASS_COUNT = 4;
		constexpr u32 MAX_FRAME_COUNT = 600;
		constexpr u32 MAX_INPUT_FRAME = 120;
		constexpr u32 MAX_QUIET_FRAMES = 120;
		constexpr u32 MAX_PRIVATE_SITES = 4096;
		constexpr u32 MAX_SITE_EVENTS = 32768;
		constexpr u32 MAX_TRANSITIONS = 1024;
		constexpr u32 MAX_CLASS_COUNT = 1000000;
		constexpr size_t MAX_ENVIRONMENT_BYTES = 64 * 1024;
		constexpr size_t MAX_PART_BYTES = 4 * 1024 * 1024;
		constexpr u32 UNASSIGNED_SITE = std::numeric_limits<u32>::max();
		constexpr std::array<u8, 16> PART_MAGIC = {
			'O', 'M', 'E', 'G', 'A', 'F', 'E', 'P', 'A', 'R', 'T', '0', '0', '0', '2', '\n'};
		constexpr size_t SHA256_DIGEST_SIZE = 32;

#ifdef _WIN32
		// This POD state is zero-initialized by the loader. The .CRT$XCT callback
		// runs before ordinary C++ constructors and therefore before Qt, Host, or
		// any emulator subprocess creation. A requested private producer cannot
		// enter normal process startup while its one inherited output remains
		// inheritable.
		volatile LONG s_process_entry_output_handle_secured = 0;
		volatile ULONG_PTR s_process_entry_output_handle_value = 0;

		[[noreturn]] void RejectProcessEntryEnvironment(const UINT exit_code)
		{
			RaiseFailFastException(nullptr, nullptr, 0);
			TerminateProcess(GetCurrentProcess(), exit_code);
			for (;;)
				Sleep(INFINITE);
		}

		int __cdecl SecureInheritedOutputAtProcessEntry()
		{
			char trace_enabled[3] = {};
			SetLastError(ERROR_SUCCESS);
			const DWORD trace_length = GetEnvironmentVariableA(
				"OMEGA_FRONTEND_TRACE", trace_enabled, static_cast<DWORD>(std::size(trace_enabled)));
			if (trace_length == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
				return 0;
			if (trace_length != 1 || trace_enabled[0] != '1')
				RejectProcessEntryEnvironment(ERROR_INVALID_DATA);

			char raw_handle[32] = {};
			const DWORD handle_length = GetEnvironmentVariableA("OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE", raw_handle,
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
				RejectProcessEntryEnvironment(ERROR_INVALID_HANDLE);

			s_process_entry_output_handle_value = static_cast<ULONG_PTR>(parsed);
			InterlockedExchange(&s_process_entry_output_handle_secured, 1);
			return 0;
		}

#if defined(_MSC_VER)
#pragma section(".CRT$XCT", read)
	} // namespace

	// /OPT:REF may discard an otherwise-unreferenced CRT initializer pointer.
	// Give the slot a stable C-linkage name and force that symbol into the final
	// image so the inherited handle is made non-inheritable before ordinary C++
	// constructors can create a descendant process.
	extern "C" __declspec(allocate(".CRT$XCT")) int(__cdecl* omega_frontend_process_entry_output_guard)() =
		SecureInheritedOutputAtProcessEntry;
#if defined(_M_IX86)
#pragma comment(linker, "/include:_omega_frontend_process_entry_output_guard")
#else
#pragma comment(linker, "/include:omega_frontend_process_entry_output_guard")
#endif

	namespace
	{
#else
		struct ProcessEntryOutputGuard
		{
			ProcessEntryOutputGuard() { SecureInheritedOutputAtProcessEntry(); }
		};
		const ProcessEntryOutputGuard s_process_entry_output_guard;
#endif
#endif

		enum class Phase
		{
			Disabled,
			Configured,
			Loading,
			Prepared,
			Armed,
			Stopping,
			Failed,
			Finalized,
		};

		enum class Scenario : u32
		{
			Idle,
			Previous,
			Next,
			Confirm,
			Back,
		};

		enum class EventClass : u32
		{
			Control,
			Transition,
			Render,
			Resource,
			Other,
		};

		enum class ResourceClass : u32
		{
			Texture,
			Font,
			Audio,
			Other,
		};

		enum class IdentityMode : u32
		{
			None,
			Site,
			Address,
		};

		struct SiteConfig
		{
			u32 guest_pc = 0;
			u32 width = 0;
			EventClass event_class = EventClass::Other;
			ResourceClass resource_class = ResourceClass::Other;
			IdentityMode identity_mode = IdentityMode::None;
		};

		struct TransitionIdentity
		{
			IdentityMode mode = IdentityMode::None;
			u32 site = 0;
			u32 value = 0;

			bool operator<(const TransitionIdentity& rhs) const
			{
				return std::tie(mode, site, value) < std::tie(rhs.mode, rhs.site, rhs.value);
			}

			bool operator==(const TransitionIdentity& rhs) const
			{
				return mode == rhs.mode && site == rhs.site && value == rhs.value;
			}
		};

		struct SiteEventKey
		{
			u32 frame = 0;
			u32 site = 0;
			EventClass event_class = EventClass::Other;

			bool operator<(const SiteEventKey& rhs) const
			{
				return std::tie(frame, site, event_class) < std::tie(rhs.frame, rhs.site, rhs.event_class);
			}
		};

		struct SiteEventRow
		{
			u32 frame = 0;
			u32 site = 0;
			EventClass event_class = EventClass::Other;
			u32 count = 0;
		};

		struct TransitionRow
		{
			u32 frame = 0;
			u32 ordinal = 0;

			bool operator==(const TransitionRow& rhs) const
			{
				return frame == rhs.frame && ordinal == rhs.ordinal;
			}
		};

		struct Report
		{
			std::array<u8, SHA256_DIGEST_SIZE> runtime_config_digest = {};
			u64 configuration_fingerprint = 0;
			u32 input_frame = 0;
			Scenario scenario = Scenario::Idle;
			u32 trial = 0;
			u32 frame_count = 0;
			std::array<u32, EVENT_CLASS_COUNT> event_counts = {};
			std::vector<SiteEventRow> site_events;
			std::vector<TransitionRow> transitions;
			std::array<u32, RESOURCE_CLASS_COUNT> resource_counts = {};
		};

		struct State
		{
			Phase phase = Phase::Disabled;
			std::string producer_identifier;
			std::string disc_image_identifier;
			std::string savestate_identifier;
			std::array<u8, SHA256_DIGEST_SIZE> runtime_config_digest = {};
			std::array<u8, SHA256_DIGEST_SIZE> environment_digest = {};
			u64 output_handle_value = 0;
			u64 configuration_fingerprint = 0;
			u32 expected_disc_crc = 0;
			Scenario scenario = Scenario::Idle;
			u32 trial = 0;
			u32 input_frame = 0;
			u32 maximum_frames = 0;
			u32 quiet_frames = 0;
			u32 frame_count = 0;
			u32 last_event_frame = 0;
			u32 next_site = 0;
			u64 controller_binding_fingerprint = 0;
			std::optional<u32> last_input_poll_frame;
			std::optional<TransitionIdentity> last_transition_identity;
			bool has_event = false;
			bool action_injected = false;
			std::string failure_reason;
			std::array<std::string, 4> action_binding_names;
			std::array<u32, 4> action_bindings = {};
			std::vector<u32> controllable_bindings;
			std::array<u32, EVENT_CLASS_COUNT> event_counts = {};
			std::array<u32, RESOURCE_CLASS_COUNT> resource_counts = {};
			std::vector<SiteConfig> sites;
			std::vector<u32> observed_site_ordinals;
			std::set<u32> configured_pcs;
			std::map<u64, u32> configured_site_indices;
			std::map<SiteEventKey, u32> site_events;
			std::map<TransitionIdentity, u32> transition_ordinals;
			std::vector<TransitionRow> transitions;
		};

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

		template <typename T>
		void SecureWipeObject(T* value) noexcept
		{
			static_assert(std::is_trivially_copyable_v<T>);
			SecureWipeMemory(value, sizeof(T));
		}

		template <typename Character>
		void SecureWipeString(std::basic_string<Character>* value)
		{
			// Expanding to the existing capacity cannot allocate and exposes every byte
			// that may have held an earlier, longer private value to the secure wipe.
			value->resize(value->capacity());
			SecureWipeMemory(value->data(), value->size() * sizeof(Character));
			value->clear();
		}

		template <typename T>
		void SecureWipeVector(std::vector<T>* value)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			value->resize(value->capacity());
			SecureWipeMemory(value->data(), value->size() * sizeof(T));
			value->clear();
		}

		template <typename T>
		void SecureWipeSet(std::set<T>* value)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			while (!value->empty())
			{
				auto node = value->extract(value->begin());
				SecureWipeObject(&node.value());
			}
		}

		template <typename T>
		class ScopedObjectWipe final
		{
		public:
			explicit ScopedObjectWipe(T* value)
				: m_value(value)
			{
			}

			~ScopedObjectWipe() { SecureWipeObject(m_value); }

			ScopedObjectWipe(const ScopedObjectWipe&) = delete;
			ScopedObjectWipe& operator=(const ScopedObjectWipe&) = delete;

		private:
			T* m_value;
		};

		template <typename Character>
		class ScopedStringWipe final
		{
		public:
			explicit ScopedStringWipe(std::basic_string<Character>* value)
				: m_value(value)
			{
			}

			~ScopedStringWipe() { SecureWipeString(m_value); }

			ScopedStringWipe(const ScopedStringWipe&) = delete;
			ScopedStringWipe& operator=(const ScopedStringWipe&) = delete;

		private:
			std::basic_string<Character>* m_value;
		};

		template <typename T>
		class ScopedVectorWipe final
		{
		public:
			explicit ScopedVectorWipe(std::vector<T>* value)
				: m_value(value)
			{
			}

			~ScopedVectorWipe() { SecureWipeVector(m_value); }

			ScopedVectorWipe(const ScopedVectorWipe&) = delete;
			ScopedVectorWipe& operator=(const ScopedVectorWipe&) = delete;

		private:
			std::vector<T>* m_value;
		};

		template <typename T>
		class ScopedSetWipe final
		{
		public:
			explicit ScopedSetWipe(std::set<T>* value)
				: m_value(value)
			{
			}

			~ScopedSetWipe() { SecureWipeSet(m_value); }

			ScopedSetWipe(const ScopedSetWipe&) = delete;
			ScopedSetWipe& operator=(const ScopedSetWipe&) = delete;

		private:
			std::set<T>* m_value;
		};

		void SecureWipeReport(Report* report)
		{
			SecureWipeObject(&report->runtime_config_digest);
			SecureWipeObject(&report->configuration_fingerprint);
			SecureWipeObject(&report->input_frame);
			SecureWipeObject(&report->scenario);
			SecureWipeObject(&report->trial);
			SecureWipeObject(&report->frame_count);
			SecureWipeObject(&report->event_counts);
			SecureWipeVector(&report->site_events);
			SecureWipeVector(&report->transitions);
			SecureWipeObject(&report->resource_counts);
		}

		class ScopedReportWipe final
		{
		public:
			explicit ScopedReportWipe(Report* report)
				: m_report(report)
			{
			}

			~ScopedReportWipe() { SecureWipeReport(m_report); }

			ScopedReportWipe(const ScopedReportWipe&) = delete;
			ScopedReportWipe& operator=(const ScopedReportWipe&) = delete;

		private:
			Report* m_report;
		};

		std::mutex s_mutex;
		State s_state;
		std::atomic_bool s_armed{false};
		std::atomic_bool s_shutdown_requested{false};

		constexpr std::array<std::string_view, SCENARIO_COUNT> SCENARIO_NAMES = {
			"idle", "previous", "next", "confirm", "back"};
		constexpr std::array<std::string_view, EVENT_CLASS_COUNT> EVENT_CLASS_NAMES = {
			"control", "transition", "render", "resource", "other"};
		constexpr std::array<std::string_view, RESOURCE_CLASS_COUNT> RESOURCE_CLASS_NAMES = {
			"texture", "font", "audio", "other"};

		size_t ToIndex(const EventClass value)
		{
			return static_cast<size_t>(value);
		}

		size_t ToIndex(const ResourceClass value)
		{
			return static_cast<size_t>(value);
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

		bool ParseU32(const std::string_view text, const int base, u32* value)
		{
			if (text.empty())
				return false;

			u32 parsed = 0;
			const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed, base);
			if (result.ec != std::errc() || result.ptr != text.data() + text.size())
				return false;

			*value = parsed;
			return true;
		}

		bool ParseU64(const std::string_view text, const int base, u64* value)
		{
			if (text.empty())
				return false;

			u64 parsed = 0;
			const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed, base);
			if (result.ec != std::errc() || result.ptr != text.data() + text.size())
				return false;

			*value = parsed;
			return true;
		}

		bool IsHexadecimal(const std::string_view text)
		{
			return !text.empty() && std::all_of(text.begin(), text.end(), [](const char character) {
				return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'F') ||
				       (character >= 'a' && character <= 'f');
			});
		}

		u8 HexadecimalNibble(const char character)
		{
			if (character >= '0' && character <= '9')
				return static_cast<u8>(character - '0');
			if (character >= 'A' && character <= 'F')
				return static_cast<u8>(character - 'A' + 10);
			return static_cast<u8>(character - 'a' + 10);
		}

		bool ParseSha256Digest(const std::string_view text, std::array<u8, SHA256_DIGEST_SIZE>* digest)
		{
			if (text.size() != digest->size() * 2 || !IsHexadecimal(text))
				return false;
			for (size_t index = 0; index < digest->size(); index++)
				(*digest)[index] = static_cast<u8>((HexadecimalNibble(text[index * 2]) << 4) |
												   HexadecimalNibble(text[index * 2 + 1]));
			return std::any_of(digest->begin(), digest->end(), [](const u8 value) { return value != 0; });
		}

		std::optional<Scenario> ParseScenario(const std::string_view text)
		{
			for (size_t index = 0; index < SCENARIO_NAMES.size(); index++)
			{
				if (text == SCENARIO_NAMES[index])
					return static_cast<Scenario>(index);
			}
			return std::nullopt;
		}

		std::optional<EventClass> ParseEventClass(const std::string_view text)
		{
			for (size_t index = 0; index < EVENT_CLASS_NAMES.size(); index++)
			{
				if (text == EVENT_CLASS_NAMES[index])
					return static_cast<EventClass>(index);
			}
			return std::nullopt;
		}

		std::optional<ResourceClass> ParseResourceClass(const std::string_view text)
		{
			for (size_t index = 0; index < RESOURCE_CLASS_NAMES.size(); index++)
			{
				if (text == RESOURCE_CLASS_NAMES[index])
					return static_cast<ResourceClass>(index);
			}
			return std::nullopt;
		}

		std::array<std::string_view, 5> SplitSiteRecord(const std::string_view record, bool* valid)
		{
			std::array<std::string_view, 5> fields;
			size_t begin = 0;
			for (size_t field = 0; field < fields.size(); field++)
			{
				const size_t separator = record.find(':', begin);
				if (field + 1 == fields.size())
				{
					if (separator != std::string_view::npos)
						return fields;
					fields[field] = record.substr(begin);
					*valid = !fields[field].empty();
					return fields;
				}
				if (separator == std::string_view::npos || separator == begin)
					return fields;
				fields[field] = record.substr(begin, separator - begin);
				begin = separator + 1;
			}
			return fields;
		}

		bool ParseSitesLocked(const std::string_view text)
		{
			size_t begin = 0;
			while (begin < text.size())
			{
				const size_t separator = text.find(';', begin);
				const size_t end = (separator == std::string_view::npos) ? text.size() : separator;
				const std::string_view record = text.substr(begin, end - begin);
				bool split_valid = false;
				const std::array<std::string_view, 5> fields = SplitSiteRecord(record, &split_valid);
				if (!split_valid || fields[0].size() != 8 || s_state.sites.size() >= MAX_PRIVATE_SITES)
					return false;

				SiteConfig config;
				ScopedObjectWipe config_wipe(&config);
				if (!ParseU32(fields[0], 16, &config.guest_pc) || (config.guest_pc % 4U) != 0 ||
					!ParseU32(fields[1], 10, &config.width) ||
					(config.width != 1 && config.width != 2 && config.width != 4 && config.width != 8 && config.width != 16))
				{
					return false;
				}

				const std::optional<EventClass> event_class = ParseEventClass(fields[2]);
				if (!event_class.has_value())
					return false;
				config.event_class = *event_class;

				if (config.event_class == EventClass::Resource)
				{
					const std::optional<ResourceClass> resource_class = ParseResourceClass(fields[3]);
					if (!resource_class.has_value())
						return false;
					config.resource_class = *resource_class;
				}
				else if (fields[3] != "-")
				{
					return false;
				}

				if (config.event_class == EventClass::Transition)
				{
					if (fields[4] == "site")
						config.identity_mode = IdentityMode::Site;
					else if (fields[4] == "address")
						config.identity_mode = IdentityMode::Address;
					else
						return false;
				}
				else if (fields[4] != "-")
				{
					return false;
				}

				u64 private_key = (static_cast<u64>(config.guest_pc) << 8) | config.width;
				ScopedObjectWipe private_key_wipe(&private_key);
				// One guest instruction has exactly one decoded width. Accepting the same PC at
				// multiple widths would let the first recompiler callback select one of several
				// private classifications depending on insertion order.
				if (s_state.configured_pcs.find(config.guest_pc) != s_state.configured_pcs.end() ||
					s_state.configured_site_indices.find(private_key) != s_state.configured_site_indices.end())
					return false;
				const u32 index = static_cast<u32>(s_state.sites.size());
				s_state.sites.push_back(config);
				if (!s_state.configured_pcs.insert(config.guest_pc).second)
					return false;
				s_state.configured_site_indices.emplace(private_key, index);

				if (separator == std::string_view::npos)
					break;
				begin = separator + 1;
				if (begin == text.size())
					return false;
			}

			if (s_state.sites.empty())
				return false;
			return std::any_of(s_state.sites.begin(), s_state.sites.end(), [](const SiteConfig& site) {
				return site.event_class == EventClass::Transition;
			});
		}

		bool ParseActionBindingsLocked(const std::string_view text)
		{
			constexpr std::array<std::string_view, 4> keys = {"previous", "next", "confirm", "back"};
			std::array<bool, 4> seen = {};
			size_t begin = 0;
			while (begin < text.size())
			{
				const size_t separator = text.find(',', begin);
				const size_t end = (separator == std::string_view::npos) ? text.size() : separator;
				const std::string_view record = text.substr(begin, end - begin);
				const size_t equals = record.find('=');
				if (equals == std::string_view::npos || equals == 0 || equals + 1 >= record.size() ||
					record.find('=', equals + 1) != std::string_view::npos)
				{
					return false;
				}

				const std::string_view key = record.substr(0, equals);
				const std::string_view value = record.substr(equals + 1);
				size_t index = keys.size();
				for (size_t candidate = 0; candidate < keys.size(); candidate++)
				{
					if (key == keys[candidate])
					{
						index = candidate;
						break;
					}
				}
				if (index == keys.size() || seen[index] || value.size() > 64)
					return false;
				seen[index] = true;
				s_state.action_binding_names[index].assign(value);

				if (separator == std::string_view::npos)
					break;
				begin = separator + 1;
				if (begin == text.size())
					return false;
			}
			return std::all_of(seen.begin(), seen.end(), [](const bool value) { return value; });
		}

		void FingerprintBytes(u64* fingerprint, const void* data, const size_t size)
		{
			const u8* bytes = static_cast<const u8*>(data);
			for (size_t index = 0; index < size; index++)
			{
				*fingerprint ^= bytes[index];
				*fingerprint *= 1099511628211ULL;
			}
		}

		void FingerprintU32(u64* fingerprint, const u32 value)
		{
			const std::array<u8, 4> bytes = {static_cast<u8>(value), static_cast<u8>(value >> 8),
				static_cast<u8>(value >> 16), static_cast<u8>(value >> 24)};
			FingerprintBytes(fingerprint, bytes.data(), bytes.size());
		}

		void FingerprintU64(u64* fingerprint, const u64 value)
		{
			const std::array<u8, 8> bytes = {static_cast<u8>(value), static_cast<u8>(value >> 8),
				static_cast<u8>(value >> 16), static_cast<u8>(value >> 24), static_cast<u8>(value >> 32),
				static_cast<u8>(value >> 40), static_cast<u8>(value >> 48), static_cast<u8>(value >> 56)};
			FingerprintBytes(fingerprint, bytes.data(), bytes.size());
		}

		void FingerprintCString(u64* fingerprint, const char* value)
		{
			const u8 present = value ? 1 : 0;
			FingerprintBytes(fingerprint, &present, sizeof(present));
			if (!value)
				return;

			const std::string_view text(value);
			FingerprintU64(fingerprint, static_cast<u64>(text.size()));
			FingerprintBytes(fingerprint, text.data(), text.size());
		}

		u64 ControllerBindingFingerprint(const Pad::ControllerInfo& info)
		{
			u64 fingerprint = 14695981039346656037ULL;
			FingerprintU64(&fingerprint, static_cast<u64>(info.bindings.size()));
			for (const InputBindingInfo& binding : info.bindings)
			{
				FingerprintCString(&fingerprint, binding.name);
				FingerprintCString(&fingerprint, binding.display_name);
				FingerprintCString(&fingerprint, binding.icon_name);
				FingerprintU32(&fingerprint, static_cast<u32>(binding.bind_type));
				FingerprintU32(&fingerprint, binding.bind_index);
				FingerprintU32(&fingerprint, static_cast<u32>(binding.generic_mapping));
			}
			return fingerprint;
		}

		u64 ConfigurationFingerprintLocked()
		{
			u64 fingerprint = 14695981039346656037ULL;
			FingerprintU32(&fingerprint, s_state.expected_disc_crc);
			FingerprintBytes(&fingerprint, s_state.producer_identifier.data(), s_state.producer_identifier.size());
			FingerprintBytes(&fingerprint, s_state.disc_image_identifier.data(), s_state.disc_image_identifier.size());
			FingerprintBytes(&fingerprint, s_state.savestate_identifier.data(), s_state.savestate_identifier.size());
			FingerprintBytes(&fingerprint, s_state.runtime_config_digest.data(), s_state.runtime_config_digest.size());
			FingerprintBytes(&fingerprint, s_state.environment_digest.data(), s_state.environment_digest.size());
			FingerprintU64(&fingerprint, s_state.controller_binding_fingerprint);
			FingerprintU32(&fingerprint, s_state.input_frame);
			FingerprintU32(&fingerprint, s_state.maximum_frames);
			FingerprintU32(&fingerprint, s_state.quiet_frames);
			for (const std::string& binding : s_state.action_binding_names)
			{
				FingerprintBytes(&fingerprint, binding.data(), binding.size());
				const u8 separator = 0;
				FingerprintBytes(&fingerprint, &separator, 1);
			}
			for (const u32 binding : s_state.action_bindings)
				FingerprintU32(&fingerprint, binding);
			for (const SiteConfig& site : s_state.sites)
			{
				FingerprintU32(&fingerprint, site.guest_pc);
				FingerprintU32(&fingerprint, site.width);
				FingerprintU32(&fingerprint, static_cast<u32>(site.event_class));
				FingerprintU32(&fingerprint, static_cast<u32>(site.resource_class));
				FingerprintU32(&fingerprint, static_cast<u32>(site.identity_mode));
			}
			return fingerprint;
		}

		bool IsRetailPatchMode()
		{
			return EmuConfig.EnablePatches && EmuConfig.EnableGameFixes && !EmuConfig.EnableCheats &&
			       !EmuConfig.EnableWideScreenPatches && !EmuConfig.EnableNoInterlacingPatches &&
			       Patch::GetActivePatchesCount() == 0 && Patch::GetActiveCheatsCount() == 0;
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
			s_armed.store(false, std::memory_order_release);
			Console.Error("[OmegaFrontendTrace] %s", diagnostic);
		}

		bool ParseConfigurationLocked()
		{
			s_state.phase = Phase::Configured;

			std::string_view value;
			if (!GetBoundedEnv("OMEGA_FRONTEND_EXPECTED_DISC_CRC", &value) || value.size() != 8 ||
				!ParseU32(value, 16, &s_state.expected_disc_crc) || s_state.expected_disc_crc == 0)
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_EXPECTED_DISC_CRC must contain exactly eight hexadecimal digits.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_FRONTEND_PRODUCER_ID", &value) || value.size() != 64 || !IsHexadecimal(value))
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_PRODUCER_ID must contain exactly 64 hexadecimal digits.");
				return false;
			}
			s_state.producer_identifier.assign(value);
			if (!GetBoundedEnv("OMEGA_FRONTEND_RUNTIME_CONFIG_DIGEST", &value) ||
				!ParseSha256Digest(value, &s_state.runtime_config_digest))
			{
				FailLocked("invalid_environment",
					"OMEGA_FRONTEND_RUNTIME_CONFIG_DIGEST must contain a nonzero 256-bit hexadecimal digest.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_FRONTEND_DISC_IMAGE_ID", &value) || value.size() != 64 || !IsHexadecimal(value))
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_DISC_IMAGE_ID must contain exactly 64 hexadecimal digits.");
				return false;
			}
			s_state.disc_image_identifier.assign(value);
			if (!GetBoundedEnv("OMEGA_FRONTEND_SAVESTATE_ID", &value) || value.size() != 64 || !IsHexadecimal(value))
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_SAVESTATE_ID must contain exactly 64 hexadecimal digits.");
				return false;
			}
			s_state.savestate_identifier.assign(value);
			if (!GetBoundedEnv("OMEGA_FRONTEND_ENVIRONMENT_DIGEST", &value) ||
				!ParseSha256Digest(value, &s_state.environment_digest))
			{
				FailLocked("invalid_environment",
					"OMEGA_FRONTEND_ENVIRONMENT_DIGEST must contain a nonzero 256-bit hexadecimal digest.");
				return false;
			}

			if (!GetBoundedEnv("OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE", &value) ||
				!ParseU64(value, 10, &s_state.output_handle_value) || s_state.output_handle_value == 0)
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE must identify the retained output file.");
				return false;
			}
#ifdef _WIN32
			if (InterlockedCompareExchange(&s_process_entry_output_handle_secured, 0, 0) != 1 ||
				s_state.output_handle_value != static_cast<u64>(s_process_entry_output_handle_value))
			{
				FailLocked("invalid_output_handle",
					"The inherited output was not secured by the process-entry guard.");
				return false;
			}
#endif

			if (!GetBoundedEnv("OMEGA_FRONTEND_SCENARIO", &value))
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_SCENARIO is required.");
				return false;
			}
			const std::optional<Scenario> scenario = ParseScenario(value);
			if (!scenario.has_value())
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_SCENARIO is invalid.");
				return false;
			}
			s_state.scenario = *scenario;

			if (!GetBoundedEnv("OMEGA_FRONTEND_TRIAL", &value) || !ParseU32(value, 10, &s_state.trial) ||
				s_state.trial >= TRIAL_COUNT)
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_TRIAL must be zero or one.");
				return false;
			}

			if (!GetBoundedEnv("OMEGA_FRONTEND_INPUT_FRAME", &value) || !ParseU32(value, 10, &s_state.input_frame) ||
				s_state.input_frame == 0 || s_state.input_frame > MAX_INPUT_FRAME)
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_INPUT_FRAME must be between 1 and 120.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_FRONTEND_FRAME_COUNT", &value) || !ParseU32(value, 10, &s_state.maximum_frames) ||
				s_state.maximum_frames == 0 || s_state.maximum_frames > MAX_FRAME_COUNT ||
				s_state.input_frame >= s_state.maximum_frames)
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_FRAME_COUNT must be between 1 and 600 and exceed the input frame.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_FRONTEND_QUIET_FRAMES", &value) || !ParseU32(value, 10, &s_state.quiet_frames) ||
				s_state.quiet_frames == 0 || s_state.quiet_frames > MAX_QUIET_FRAMES ||
				s_state.input_frame + s_state.quiet_frames > s_state.maximum_frames)
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_QUIET_FRAMES must fit after the input frame and be between 1 and 120.");
				return false;
			}

			if (!GetBoundedEnv("OMEGA_FRONTEND_ACTION_BINDINGS", &value) || !ParseActionBindingsLocked(value))
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_ACTION_BINDINGS must define previous, next, confirm, and back exactly once.");
				return false;
			}
			if (!GetBoundedEnv("OMEGA_FRONTEND_SITES", &value) || !ParseSitesLocked(value))
			{
				FailLocked("invalid_environment", "OMEGA_FRONTEND_SITES is invalid or has no transition observer.");
				return false;
			}

#if !defined(_WIN32) || (!defined(_M_X64) && !defined(_M_AMD64))
			FailLocked("unsupported_host", "The private front-end producer requires a Windows x86-64 host build.");
			return false;
#endif
#ifdef _WIN32
			if (s_state.output_handle_value > static_cast<u64>(std::numeric_limits<std::uintptr_t>::max()))
			{
				FailLocked("invalid_output_handle", "The inherited output handle exceeded the host pointer width.");
				return false;
			}
			HANDLE output_handle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(s_state.output_handle_value));
			BY_HANDLE_FILE_INFORMATION output_information = {};
			DWORD output_handle_flags = 0;
			if (GetFileType(output_handle) != FILE_TYPE_DISK ||
				!GetFileInformationByHandle(output_handle, &output_information) ||
				!GetHandleInformation(output_handle, &output_handle_flags))
			{
				FailLocked("invalid_output_handle", "The inherited output is not an accessible disk file.");
				return false;
			}
			const u64 output_size = (static_cast<u64>(output_information.nFileSizeHigh) << 32) |
			                        output_information.nFileSizeLow;
			if (
				(output_information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
				output_information.nNumberOfLinks != 1 || output_size != 0 ||
				(output_handle_flags & HANDLE_FLAG_INHERIT) != 0)
			{
				FailLocked("invalid_output_handle", "The inherited output is not an empty retained plain file.");
				return false;
			}
#endif
			if (!EmuConfig.Cpu.Recompiler.EnableEE)
			{
				FailLocked("unsupported_execution_mode", "The private front-end producer requires the EE recompiler.");
				return false;
			}
			if (!IsRetailPatchMode())
			{
				FailLocked("non_retail_patch_mode",
					"Compatibility patches and game fixes must remain enabled, with cheats and non-retail patches disabled.");
				return false;
			}
			if (CBreakPoints::GetNumMemchecks() != 0 || CBreakPoints::GetNumBreakpoints() != 0)
			{
				FailLocked("ordinary_debug_facility_present", "Remove ordinary debugger breakpoints and memchecks before capture.");
				return false;
			}
			if (g_InputRecording.isActive())
			{
				FailLocked("input_recording_present", "Stop ordinary input recording before capture.");
				return false;
			}

			s_state.observed_site_ordinals.assign(s_state.sites.size(), UNASSIGNED_SITE);
			return true;
		}

		bool BindControllerActionsLocked()
		{
			PadBase* pad = Pad::GetPad(0);
			if (!pad || pad->GetType() != Pad::ControllerType::DualShock2)
			{
				FailLocked("unsupported_controller", "Controller port one must contain a DualShock 2.");
				return false;
			}
			for (u32 controller = 1; controller < Pad::NUM_CONTROLLER_PORTS; controller++)
			{
				if (Pad::HasConnectedPad(static_cast<u8>(controller)))
				{
					FailLocked("unsupported_controller", "Only controller port one may be connected during capture.");
					return false;
				}
			}

			const Pad::ControllerInfo& info = pad->GetInfo();
			s_state.controller_binding_fingerprint = ControllerBindingFingerprint(info);
			std::set<u32> controllable_bindings;
			ScopedSetWipe controllable_bindings_wipe(&controllable_bindings);
			for (const InputBindingInfo& binding : info.bindings)
			{
				if (binding.bind_type != InputBindingInfo::Type::Motor)
					controllable_bindings.insert(binding.bind_index);
			}
			s_state.controllable_bindings.assign(controllable_bindings.begin(), controllable_bindings.end());
			std::set<u32> unique_bindings;
			ScopedSetWipe unique_bindings_wipe(&unique_bindings);
			for (size_t index = 0; index < s_state.action_binding_names.size(); index++)
			{
				const std::optional<u32> binding = info.GetBindIndex(s_state.action_binding_names[index]);
				if (!binding.has_value())
				{
					FailLocked("invalid_action_binding", "A configured action binding is absent or duplicated.");
					return false;
				}
				const InputBindingInfo& binding_info = info.bindings[*binding];
				if (binding_info.bind_type != InputBindingInfo::Type::Button)
				{
					FailLocked("invalid_action_binding", "Every configured front-end action must be a digital button.");
					return false;
				}
				const u32 bind_index = binding_info.bind_index;
				if (!unique_bindings.insert(bind_index).second)
				{
					FailLocked("invalid_action_binding", "A configured action binding is absent or duplicated.");
					return false;
				}
				s_state.action_bindings[index] = bind_index;
			}
			for (const u32 binding : s_state.controllable_bindings)
				Pad::SetControllerState(0, binding, 0.0f);
			s_state.configuration_fingerprint = ConfigurationFingerprintLocked();
			return true;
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
				const DWORD chunk = static_cast<DWORD>(
					std::min<size_t>(bytes.size() - offset, std::numeric_limits<DWORD>::max()));
				DWORD written = 0;
				if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr) || written != chunk)
					success = false;
				offset += written;
			}
			if (success && !FlushFileBuffers(file))
				success = false;
			BY_HANDLE_FILE_INFORMATION after = {};
			const u64 expected_size = static_cast<u64>(bytes.size());
			if (success)
			{
				success = GetFileInformationByHandle(file, &after) &&
				          (after.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
				          after.nNumberOfLinks == 1 && after.dwVolumeSerialNumber == before.dwVolumeSerialNumber &&
				          after.nFileIndexHigh == before.nFileIndexHigh && after.nFileIndexLow == before.nFileIndexLow &&
				          (((static_cast<u64>(after.nFileSizeHigh) << 32) | after.nFileSizeLow) == expected_size);
			}
			if (!CloseHandle(file))
				success = false;
			return success;
#else
			SecureWipeObject(handle_value);
			return false;
#endif
		}

		void AppendU32(std::vector<u8>* output, const u32 value)
		{
			output->push_back(static_cast<u8>(value));
			output->push_back(static_cast<u8>(value >> 8));
			output->push_back(static_cast<u8>(value >> 16));
			output->push_back(static_cast<u8>(value >> 24));
		}

		void AppendU64(std::vector<u8>* output, const u64 value)
		{
			AppendU32(output, static_cast<u32>(value));
			AppendU32(output, static_cast<u32>(value >> 32));
		}

		bool ConsumeU32(const std::span<const u8> input, size_t* cursor, u32* value)
		{
			if (*cursor > input.size() || input.size() - *cursor < sizeof(u32))
				return false;
			const u8* bytes = input.data() + *cursor;
			*value = static_cast<u32>(bytes[0]) | (static_cast<u32>(bytes[1]) << 8) |
			         (static_cast<u32>(bytes[2]) << 16) | (static_cast<u32>(bytes[3]) << 24);
			*cursor += sizeof(u32);
			return true;
		}

		bool ConsumeU64(const std::span<const u8> input, size_t* cursor, u64* value)
		{
			u32 low = 0;
			u32 high = 0;
			if (!ConsumeU32(input, cursor, &low) || !ConsumeU32(input, cursor, &high))
				return false;
			*value = static_cast<u64>(low) | (static_cast<u64>(high) << 32);
			return true;
		}

		bool ConsumeBytes(const std::span<const u8> input, size_t* cursor, const std::span<u8> output)
		{
			if (*cursor > input.size() || output.size() > input.size() - *cursor)
				return false;
			std::copy_n(input.data() + *cursor, output.size(), output.data());
			*cursor += output.size();
			return true;
		}

		void CurrentSiteEventRowsLocked(std::vector<SiteEventRow>* rows)
		{
			rows->reserve(s_state.site_events.size());
			for (const auto& [key, count] : s_state.site_events)
				rows->push_back({key.frame, key.site, key.event_class, count});
		}

		bool ValidateReport(const Report& report)
		{
			if (!std::any_of(report.runtime_config_digest.begin(), report.runtime_config_digest.end(),
					[](const u8 value) { return value != 0; }) ||
				static_cast<u32>(report.scenario) >= SCENARIO_COUNT || report.trial >= TRIAL_COUNT ||
				report.input_frame == 0 || report.input_frame > MAX_INPUT_FRAME || report.frame_count == 0 ||
				report.frame_count > MAX_FRAME_COUNT || report.input_frame >= report.frame_count ||
				report.site_events.empty() || report.site_events.size() > MAX_SITE_EVENTS ||
				report.transitions.empty() || report.transitions.size() > MAX_TRANSITIONS)
			{
				return false;
			}

			for (const u32 count : report.event_counts)
			{
				if (count > MAX_CLASS_COUNT)
					return false;
			}
			for (const u32 count : report.resource_counts)
			{
				if (count > MAX_CLASS_COUNT)
					return false;
			}

			std::array<u32, EVENT_CLASS_COUNT> observed_counts = {};
			std::array<u32, MAX_FRAME_COUNT> transition_site_histogram = {};
			std::array<std::optional<EventClass>, MAX_PRIVATE_SITES> observed_classes;
			u32 next_site = 0;
			std::optional<SiteEventKey> previous_key;
			for (const SiteEventRow& row : report.site_events)
			{
				if (row.frame >= report.frame_count || row.site >= MAX_PRIVATE_SITES ||
					static_cast<u32>(row.event_class) >= EVENT_CLASS_COUNT || row.count == 0 || row.count > MAX_CLASS_COUNT)
				{
					return false;
				}
				const SiteEventKey key{row.frame, row.site, row.event_class};
				if (previous_key.has_value() && !(previous_key.value() < key))
					return false;
				previous_key = key;

				if (!observed_classes[row.site].has_value())
				{
					if (row.site != next_site)
						return false;
					observed_classes[row.site] = row.event_class;
					++next_site;
				}
				else if (*observed_classes[row.site] != row.event_class)
				{
					return false;
				}

				u32& total = observed_counts[ToIndex(row.event_class)];
				if (row.count > MAX_CLASS_COUNT - total)
					return false;
				total += row.count;
				if (row.event_class == EventClass::Transition)
				{
					u32& frame_total = transition_site_histogram[row.frame];
					if (row.count > MAX_CLASS_COUNT - frame_total)
						return false;
					frame_total += row.count;
				}
			}
			if (observed_counts != report.event_counts)
				return false;

			std::array<bool, MAX_TRANSITIONS> seen_ordinals = {};
			std::array<u32, MAX_FRAME_COUNT> transition_row_histogram = {};
			u32 next_ordinal = 0;
			std::optional<u32> previous_ordinal;
			u32 previous_frame = 0;
			for (size_t index = 0; index < report.transitions.size(); index++)
			{
				const TransitionRow& row = report.transitions[index];
				if (row.frame >= report.frame_count || row.ordinal >= MAX_TRANSITIONS ||
					(index != 0 && row.frame < previous_frame) ||
					(previous_ordinal.has_value() && *previous_ordinal == row.ordinal))
				{
					return false;
				}
				if (!seen_ordinals[row.ordinal])
				{
					if (row.ordinal != next_ordinal)
						return false;
					seen_ordinals[row.ordinal] = true;
					++next_ordinal;
				}
				previous_frame = row.frame;
				previous_ordinal = row.ordinal;
				++transition_row_histogram[row.frame];
			}
			if (report.transitions.size() != report.event_counts[ToIndex(EventClass::Transition)])
				return false;
			if (transition_site_histogram != transition_row_histogram)
				return false;

			u32 resource_total = 0;
			for (const u32 count : report.resource_counts)
			{
				if (count > MAX_CLASS_COUNT - resource_total)
					return false;
				resource_total += count;
			}
			return resource_total == report.event_counts[ToIndex(EventClass::Resource)];
		}

		void SerializePart(const Report& report, std::vector<u8>* bytes)
		{
			bytes->reserve(PART_MAGIC.size() + report.runtime_config_digest.size() + 64 +
						   report.site_events.size() * 16 + report.transitions.size() * 8);
			bytes->insert(bytes->end(), PART_MAGIC.begin(), PART_MAGIC.end());
			bytes->insert(bytes->end(), report.runtime_config_digest.begin(), report.runtime_config_digest.end());
			AppendU64(bytes, report.configuration_fingerprint);
			AppendU32(bytes, report.input_frame);
			AppendU32(bytes, static_cast<u32>(report.scenario));
			AppendU32(bytes, report.trial);
			AppendU32(bytes, report.frame_count);
			for (const u32 count : report.event_counts)
				AppendU32(bytes, count);
			AppendU32(bytes, static_cast<u32>(report.site_events.size()));
			for (const SiteEventRow& row : report.site_events)
			{
				AppendU32(bytes, row.frame);
				AppendU32(bytes, row.site);
				AppendU32(bytes, static_cast<u32>(row.event_class));
				AppendU32(bytes, row.count);
			}
			AppendU32(bytes, static_cast<u32>(report.transitions.size()));
			for (const TransitionRow& row : report.transitions)
			{
				AppendU32(bytes, row.frame);
				AppendU32(bytes, row.ordinal);
			}
			for (const u32 count : report.resource_counts)
				AppendU32(bytes, count);
		}

		bool DeserializePart(const std::span<const u8> bytes, Report* report)
		{
			if (bytes.size() < PART_MAGIC.size() || bytes.size() > MAX_PART_BYTES ||
				!std::equal(PART_MAGIC.begin(), PART_MAGIC.end(), bytes.begin()))
			{
				return false;
			}

			size_t cursor = PART_MAGIC.size();
			u32 scenario = 0;
			u32 site_count = 0;
			u32 transition_count = 0;
			if (!ConsumeBytes(bytes, &cursor, report->runtime_config_digest) ||
				!ConsumeU64(bytes, &cursor, &report->configuration_fingerprint) ||
				!ConsumeU32(bytes, &cursor, &report->input_frame) || !ConsumeU32(bytes, &cursor, &scenario) ||
				!ConsumeU32(bytes, &cursor, &report->trial) || !ConsumeU32(bytes, &cursor, &report->frame_count))
			{
				return false;
			}
			report->scenario = static_cast<Scenario>(scenario);
			for (u32& count : report->event_counts)
			{
				if (!ConsumeU32(bytes, &cursor, &count))
					return false;
			}
			if (!ConsumeU32(bytes, &cursor, &site_count) || site_count == 0 || site_count > MAX_SITE_EVENTS)
				return false;
			report->site_events.reserve(site_count);
			for (u32 index = 0; index < site_count; index++)
			{
				SiteEventRow row;
				u32 event_class = 0;
				if (!ConsumeU32(bytes, &cursor, &row.frame) || !ConsumeU32(bytes, &cursor, &row.site) ||
					!ConsumeU32(bytes, &cursor, &event_class) || !ConsumeU32(bytes, &cursor, &row.count))
				{
					return false;
				}
				row.event_class = static_cast<EventClass>(event_class);
				report->site_events.push_back(row);
			}
			if (!ConsumeU32(bytes, &cursor, &transition_count) || transition_count == 0 || transition_count > MAX_TRANSITIONS)
				return false;
			report->transitions.reserve(transition_count);
			for (u32 index = 0; index < transition_count; index++)
			{
				TransitionRow row;
				if (!ConsumeU32(bytes, &cursor, &row.frame) || !ConsumeU32(bytes, &cursor, &row.ordinal))
					return false;
				report->transitions.push_back(row);
			}
			for (u32& count : report->resource_counts)
			{
				if (!ConsumeU32(bytes, &cursor, &count))
					return false;
			}
			return cursor == bytes.size() && ValidateReport(*report);
		}

		bool ReportsMatchIgnoringTrial(const Report& primary, const Report& repeat)
		{
			if (primary.runtime_config_digest != repeat.runtime_config_digest ||
				primary.input_frame != repeat.input_frame || primary.scenario != repeat.scenario ||
				primary.configuration_fingerprint != repeat.configuration_fingerprint ||
				primary.frame_count != repeat.frame_count || primary.event_counts != repeat.event_counts ||
				primary.resource_counts != repeat.resource_counts || primary.site_events.size() != repeat.site_events.size() ||
				primary.transitions.size() != repeat.transitions.size())
			{
				return false;
			}
			for (size_t index = 0; index < primary.site_events.size(); index++)
			{
				const SiteEventRow& lhs = primary.site_events[index];
				const SiteEventRow& rhs = repeat.site_events[index];
				if (lhs.frame != rhs.frame || lhs.site != rhs.site || lhs.event_class != rhs.event_class || lhs.count != rhs.count)
					return false;
			}
			return primary.transitions == repeat.transitions;
		}

		void ScrubStateLocked()
		{
#ifdef _WIN32
			if (s_state.output_handle_value != 0)
			{
				HANDLE output = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(s_state.output_handle_value));
				CloseHandle(output);
				s_state.output_handle_value = 0;
			}
#endif
			if (s_state.last_input_poll_frame.has_value())
			{
				SecureWipeObject(&s_state.last_input_poll_frame.value());
				s_state.last_input_poll_frame.reset();
			}
			if (s_state.last_transition_identity.has_value())
			{
				SecureWipeObject(&s_state.last_transition_identity.value());
				s_state.last_transition_identity.reset();
			}
			SecureWipeString(&s_state.producer_identifier);
			SecureWipeString(&s_state.disc_image_identifier);
			SecureWipeString(&s_state.savestate_identifier);
			SecureWipeObject(&s_state.runtime_config_digest);
			SecureWipeObject(&s_state.environment_digest);
			SecureWipeObject(&s_state.output_handle_value);
			SecureWipeString(&s_state.failure_reason);
			for (std::string& binding : s_state.action_binding_names)
				SecureWipeString(&binding);
			SecureWipeObject(&s_state.action_bindings);
			SecureWipeVector(&s_state.controllable_bindings);
			SecureWipeObject(&s_state.event_counts);
			SecureWipeObject(&s_state.resource_counts);
			SecureWipeVector(&s_state.sites);
			SecureWipeVector(&s_state.observed_site_ordinals);
			SecureWipeSet(&s_state.configured_pcs);
			for (auto iterator = s_state.configured_site_indices.begin(); iterator != s_state.configured_site_indices.end();)
			{
				auto node = s_state.configured_site_indices.extract(iterator++);
				SecureWipeObject(&node.key());
				SecureWipeObject(&node.mapped());
			}
			for (auto iterator = s_state.site_events.begin(); iterator != s_state.site_events.end();)
			{
				auto node = s_state.site_events.extract(iterator++);
				SecureWipeObject(&node.key());
				SecureWipeObject(&node.mapped());
			}
			for (auto iterator = s_state.transition_ordinals.begin(); iterator != s_state.transition_ordinals.end();)
			{
				auto node = s_state.transition_ordinals.extract(iterator++);
				SecureWipeObject(&node.key());
				SecureWipeObject(&node.mapped());
			}
			SecureWipeVector(&s_state.transitions);
			SecureWipeObject(&s_state.configuration_fingerprint);
			SecureWipeObject(&s_state.expected_disc_crc);
			SecureWipeObject(&s_state.scenario);
			SecureWipeObject(&s_state.trial);
			SecureWipeObject(&s_state.input_frame);
			SecureWipeObject(&s_state.maximum_frames);
			SecureWipeObject(&s_state.quiet_frames);
			SecureWipeObject(&s_state.frame_count);
			SecureWipeObject(&s_state.last_event_frame);
			SecureWipeObject(&s_state.next_site);
			SecureWipeObject(&s_state.controller_binding_fingerprint);
			SecureWipeObject(&s_state.has_event);
			SecureWipeObject(&s_state.action_injected);
			SecureWipeObject(&s_state.phase);
			State finalized;
			finalized.phase = Phase::Finalized;
			s_state = std::move(finalized);
		}

		bool ControllerStillSupportedLocked()
		{
			PadBase* pad = Pad::GetPad(0);
			if (!pad || pad->GetType() != Pad::ControllerType::DualShock2)
			{
				return false;
			}

			const Pad::ControllerInfo& info = pad->GetInfo();
			if (ControllerBindingFingerprint(info) != s_state.controller_binding_fingerprint)
				return false;
			for (size_t index = 0; index < s_state.action_binding_names.size(); index++)
			{
				const std::optional<u32> binding = info.GetBindIndex(s_state.action_binding_names[index]);
				if (!binding.has_value() || *binding >= info.bindings.size())
					return false;
				const InputBindingInfo& binding_info = info.bindings[*binding];
				if (binding_info.bind_type != InputBindingInfo::Type::Button ||
					binding_info.bind_index != s_state.action_bindings[index])
				{
					return false;
				}
			}
			for (u32 controller = 1; controller < Pad::NUM_CONTROLLER_PORTS; controller++)
			{
				if (Pad::HasConnectedPad(static_cast<u8>(controller)))
					return false;
			}
			return true;
		}
	} // namespace

	bool IsRequested()
	{
		std::string_view value;
		return GetBoundedEnv("OMEGA_FRONTEND_TRACE", &value) && value == "1";
	}

	bool IsArmed()
	{
		return s_armed.load(std::memory_order_acquire);
	}

	bool WantsEeLoadSite(const u32 guest_pc)
	{
		if (!IsArmed())
			return false;
		std::lock_guard lock(s_mutex);
		return s_state.phase == Phase::Armed && s_state.configured_pcs.find(guest_pc) != s_state.configured_pcs.end();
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
					s_state.phase = Phase::Loading;
			}
			else if (s_state.phase != Phase::Failed)
			{
				FailLocked("unexpected_savestate_reload",
					"A second savestate load interrupted the private front-end trial.");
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
		if (s_state.phase != Phase::Loading)
		{
			FailLocked("invalid_lifecycle", "The private front-end producer was not configured before savestate completion.");
			return false;
		}
		if (VMManager::GetDiscCRC() != s_state.expected_disc_crc)
		{
			FailLocked("wrong_disc", "The active disc CRC does not match the privately configured owner gate.");
			return false;
		}
		if (!BindControllerActionsLocked())
			return false;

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
			if (s_state.phase != Phase::Prepared)
			{
				if (s_state.phase != Phase::Failed)
				{
					FailLocked("invalid_lifecycle",
						"The coordinated front-end arm was committed outside its prepared savestate lifecycle.");
				}
				request_shutdown = s_state.phase == Phase::Failed;
			}
			else
			{
				s_state.phase = Phase::Armed;
				s_armed.store(true, std::memory_order_release);
				committed = true;
			}
		}
		if (request_shutdown)
			RequestShutdown();
		if (committed)
			Console.WriteLn("[OmegaFrontendTrace] Armed one private aggregate trial.");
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
				FailLocked("savestate_required", "Front-end capture requires an initial savestate.");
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
					"A VM reset started while the front-end trace owned observations; the trial was discarded.");
			}
			request_shutdown = s_state.phase == Phase::Failed;
		}
		if (request_shutdown)
			RequestShutdown();
	}

	u32 RegisterEeLoadSite(const u32 guest_pc, const u32 width, const bool store)
	{
		if (!IsArmed())
			return 0;

		bool request_shutdown = false;
		u32 token = 0;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Armed || s_state.configured_pcs.find(guest_pc) == s_state.configured_pcs.end())
				return 0;
			const u64 private_key = (static_cast<u64>(guest_pc) << 8) | width;
			const auto found = s_state.configured_site_indices.find(private_key);
			if (store || found == s_state.configured_site_indices.end())
			{
				FailLocked("configured_site_mismatch",
					"A configured front-end site compiled with a different width, opcode class, or store access.");
				request_shutdown = true;
			}
			else
			{
				token = found->second + 1U;
			}
		}
		if (request_shutdown)
			RequestShutdown();
		return token;
	}

	void OnEeLoad(const u32 standardized_address, const u32 opaque_site_token)
	{
		if (!IsArmed() || opaque_site_token == 0)
			return;

		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Armed)
				return;
			const u32 config_index = opaque_site_token - 1U;
			if (config_index >= s_state.sites.size())
			{
				FailLocked("invalid_site_token", "A private front-end observer received an invalid anonymous token.");
				request_shutdown = true;
			}
			else
			{
				const SiteConfig& config = s_state.sites[config_index];
				if ((standardized_address % config.width) != 0)
				{
					FailLocked("unaligned_access", "A configured private front-end observer received an unaligned EE load.");
					request_shutdown = true;
				}
				else
				{
					std::optional<TransitionIdentity> transition_identity;
					if (config.event_class == EventClass::Transition)
					{
						transition_identity = TransitionIdentity{config.identity_mode, config_index,
							(config.identity_mode == IdentityMode::Site) ? 0 : standardized_address};
						if (s_state.last_transition_identity.has_value() &&
							*s_state.last_transition_identity == *transition_identity)
						{
							return;
						}
					}

					const size_t class_index = ToIndex(config.event_class);
					const bool new_site = s_state.observed_site_ordinals[config_index] == UNASSIGNED_SITE;
					const u32 site_ordinal = new_site ? s_state.next_site : s_state.observed_site_ordinals[config_index];
					const SiteEventKey site_key{s_state.frame_count, site_ordinal, config.event_class};
					const auto site_event = s_state.site_events.find(site_key);
					const bool new_site_event = site_event == s_state.site_events.end();
					const bool new_transition_identity = transition_identity.has_value() &&
					                                     s_state.transition_ordinals.find(*transition_identity) == s_state.transition_ordinals.end();

					if (s_state.event_counts[class_index] >= MAX_CLASS_COUNT ||
						(config.event_class == EventClass::Resource &&
							s_state.resource_counts[ToIndex(config.resource_class)] >= MAX_CLASS_COUNT) ||
						(new_site && s_state.next_site >= MAX_PRIVATE_SITES) ||
						(new_site_event && s_state.site_events.size() >= MAX_SITE_EVENTS) ||
						(!new_site_event && site_event->second >= MAX_CLASS_COUNT) ||
						(transition_identity.has_value() && s_state.transitions.size() >= MAX_TRANSITIONS) ||
						(new_transition_identity && s_state.transition_ordinals.size() >= MAX_TRANSITIONS))
					{
						FailLocked("capacity_exceeded", "A bounded front-end aggregate reached its configured capacity.");
						request_shutdown = true;
					}
					else
					{
						if (new_site)
						{
							s_state.observed_site_ordinals[config_index] = s_state.next_site;
							++s_state.next_site;
						}
						u32& site_count = s_state.site_events[site_key];
						++site_count;
						++s_state.event_counts[class_index];
						if (config.event_class == EventClass::Resource)
							++s_state.resource_counts[ToIndex(config.resource_class)];

						if (transition_identity.has_value())
						{
							auto found = s_state.transition_ordinals.find(*transition_identity);
							if (found == s_state.transition_ordinals.end())
							{
								const u32 ordinal = static_cast<u32>(s_state.transition_ordinals.size());
								found = s_state.transition_ordinals.emplace(*transition_identity, ordinal).first;
							}
							s_state.transitions.push_back({s_state.frame_count, found->second});
							s_state.last_transition_identity = *transition_identity;
						}
						s_state.has_event = true;
						s_state.last_event_frame = s_state.frame_count;
					}
				}
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnUnsupportedEeAccess(const u32 guest_pc)
	{
		if (!IsArmed())
			return;
		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase == Phase::Armed && s_state.configured_pcs.find(guest_pc) != s_state.configured_pcs.end())
			{
				FailLocked("configured_site_mismatch",
					"A configured front-end site compiled with a different width, opcode class, or store access.");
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
				FailLocked("ordinary_memcheck_present", "An ordinary debugger memcheck was enabled during capture.");
				request_shutdown = true;
			}
		}
		if (request_shutdown)
			RequestShutdown();
	}

	void OnInputPolled()
	{
		if (!IsArmed())
			return;

		bool request_shutdown = false;
		{
			std::lock_guard lock(s_mutex);
			if (s_state.phase != Phase::Armed)
				return;
			if (!ControllerStillSupportedLocked())
			{
				FailLocked("controller_changed", "The capture controller changed while the producer was armed.");
				request_shutdown = true;
			}
			else if (!s_state.last_input_poll_frame.has_value() || *s_state.last_input_poll_frame != s_state.frame_count)
			{
				s_state.last_input_poll_frame = s_state.frame_count;
				for (const u32 binding : s_state.controllable_bindings)
					Pad::SetControllerState(0, binding, 0.0f);

				if (s_state.frame_count == s_state.input_frame && s_state.scenario != Scenario::Idle)
				{
					const size_t action_index = static_cast<size_t>(s_state.scenario) - 1U;
					Pad::SetControllerState(0, s_state.action_bindings[action_index], 1.0f);
					s_state.action_injected = true;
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
			if (CBreakPoints::GetNumBreakpoints() != 0 || CBreakPoints::GetNumMemchecks() != 0)
			{
				FailLocked("ordinary_debug_facility_present", "An ordinary debugger breakpoint or memcheck was enabled during capture.");
				request_shutdown = true;
			}
			else if (!EmuConfig.Cpu.Recompiler.EnableEE || VMManager::GetDiscCRC() != s_state.expected_disc_crc)
			{
				FailLocked("runtime_identity_changed", "The execution mode or privately gated disc identity changed during capture.");
				request_shutdown = true;
			}
			else if (!ControllerStillSupportedLocked())
			{
				FailLocked("controller_changed", "The capture controller changed while the producer was armed.");
				request_shutdown = true;
			}
			else if (!IsRetailPatchMode())
			{
				FailLocked("non_retail_patch_mode", "A required compatibility setting or non-retail patch mode changed during capture.");
				request_shutdown = true;
			}
			else if (g_InputRecording.isActive())
			{
				FailLocked("input_recording_present", "Ordinary input recording became active during capture.");
				request_shutdown = true;
			}
			else if (s_state.frame_count == std::numeric_limits<u32>::max())
			{
				FailLocked("counter_overflow", "The front-end frame counter overflowed.");
				request_shutdown = true;
			}
			else
			{
				++s_state.frame_count;
				const bool input_complete = s_state.scenario == Scenario::Idle ?
				                                s_state.frame_count > s_state.input_frame :
				                                s_state.action_injected;
				if (s_state.frame_count >= s_state.maximum_frames ||
					(input_complete && s_state.has_event && s_state.frame_count > s_state.last_event_frame &&
						s_state.frame_count - s_state.last_event_frame >= s_state.quiet_frames))
				{
					s_state.phase = Phase::Stopping;
					s_armed.store(false, std::memory_order_release);
					request_shutdown = true;
				}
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
		if (s_state.phase != Phase::Stopping)
		{
			if (s_state.phase != Phase::Failed)
				FailLocked("capture_interrupted", "The private front-end trial ended before its bounded stopping condition.");
			ScrubStateLocked();
			return;
		}

		Report report;
		ScopedReportWipe report_wipe(&report);
		report.runtime_config_digest = s_state.runtime_config_digest;
		report.configuration_fingerprint = s_state.configuration_fingerprint;
		report.input_frame = s_state.input_frame;
		report.scenario = s_state.scenario;
		report.trial = s_state.trial;
		report.frame_count = s_state.frame_count;
		report.event_counts = s_state.event_counts;
		CurrentSiteEventRowsLocked(&report.site_events);
		report.transitions = s_state.transitions;
		report.resource_counts = s_state.resource_counts;
		const bool input_valid = (s_state.scenario == Scenario::Idle) ? !s_state.action_injected : s_state.action_injected;
		if (!input_valid || !ValidateReport(report))
		{
			FailLocked("invalid_report", "The private front-end trial did not satisfy the bounded aggregate contract.");
			ScrubStateLocked();
			return;
		}

		std::vector<u8> part;
		ScopedVectorWipe part_wipe(&part);
		SerializePart(report, &part);
		Report round_trip_report;
		ScopedReportWipe round_trip_report_wipe(&round_trip_report);
		if (part.empty() || part.size() > MAX_PART_BYTES || !DeserializePart(part, &round_trip_report) ||
			round_trip_report.trial != report.trial || !ReportsMatchIgnoringTrial(report, round_trip_report) ||
			!WriteRetainedOutputHandle(&s_state.output_handle_value, part))
		{
			FailLocked("private_publish_failed", "The private front-end trial fragment could not be written through its retained handle.");
			ScrubStateLocked();
			return;
		}
		Console.WriteLn("[OmegaFrontendTrace] Private aggregate trial evidence finalized.");
		ScrubStateLocked();
	}
} // namespace OmegaFrontendTrace
