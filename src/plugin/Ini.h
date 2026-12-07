// Hearthcooking - cook by hand in Skyrim Special Edition.
// Copyright (C) 2026 evodube. GPL-3.0 (LICENSE.txt).
#pragma once
// The mod's own INI, read and written directly as a file.
//
// Not through Windows' GetPrivateProfileString / WritePrivateProfileString: INI cache mods (PrivateProfileRedirector,
// common in large mod lists) intercept those calls and keep the file in memory, so a change shows in game but never
// reaches the file; and the calls resolve a relative path from the working folder, which a launcher can change.
// Here the path is made from the game's own folder, and each change re-reads the file, applies the change and writes
// it back, so lines edited by hand while the game runs are kept. Comments, blank lines and order are kept as they are.
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#ifdef _WIN32
#	include <Windows.h>
#endif

namespace Ini
{
	class File
	{
	public:
		explicit File(std::string a_name) :
			_name(std::move(a_name))
		{}

		// <game folder>\Data\SKSE\Plugins\<name> (the relative path if the game's folder can't be had)
		std::filesystem::path Path() const
		{
			std::filesystem::path rel = std::filesystem::path("Data") / "SKSE" / "Plugins" / _name;
#ifdef _WIN32
			wchar_t buf[MAX_PATH * 4]{};
			const auto n = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
			if (n > 0 && n < std::size(buf)) {
				return std::filesystem::path(buf).parent_path() / rel;
			}
#endif
			return rel;
		}

		// (re)reads the file; a missing file reads as empty
		void Load()
		{
			std::lock_guard lk(_mtx);
			_lines = Read();
			_loaded = true;
		}

		// the value as written after '=' (spaces trimmed, surrounding quotes removed), or nothing if there's no such key
		std::optional<std::string> Get(std::string_view a_section, std::string_view a_key)
		{
			std::lock_guard lk(_mtx);
			EnsureLoaded();
			const auto at = Find(_lines, a_section, a_key);
			if (!at) {
				return std::nullopt;
			}
			return ValueOf(_lines[*at]);
		}

		std::string Get(std::string_view a_section, std::string_view a_key, std::string_view a_def)
		{
			auto v = Get(a_section, a_key);
			return v ? *v : std::string(a_def);
		}

		int GetInt(std::string_view a_section, std::string_view a_key, int a_def)
		{
			const auto v = Get(a_section, a_key);
			if (!v || v->empty()) {
				return a_def;
			}
			try {
				return std::stoi(*v);
			} catch (...) {
				return a_def;
			}
		}

		// every key=value in a section, in file order
		std::vector<std::pair<std::string, std::string>> Section(std::string_view a_section)
		{
			std::lock_guard lk(_mtx);
			EnsureLoaded();
			std::vector<std::pair<std::string, std::string>> out;
			bool in = false;
			for (const auto& line : _lines) {
				std::string sec;
				if (IsHeader(line, sec)) {
					in = Same(sec, a_section);
					continue;
				}
				std::string key;
				if (in && IsKey(line, key)) {
					out.emplace_back(key, ValueOf(line));
				}
			}
			return out;
		}

		// A batch of changes made inside a_edit (Set / Remove / RemoveSection on the Edit passed in), written once.
		// The file is read again first, so changes made to it by hand since are kept. False if it couldn't be written.
		class Edit
		{
		public:
			void Set(std::string_view a_section, std::string_view a_key, std::string_view a_value)
			{
				SetLine(*_lines, a_section, a_key, std::string(Trim(a_key)) + "=" + std::string(a_value));
			}
			void Remove(std::string_view a_section, std::string_view a_key)
			{
				if (const auto at = Find(*_lines, a_section, a_key)) {
					_lines->erase(_lines->begin() + static_cast<std::ptrdiff_t>(*at));
				}
			}
			void RemoveSection(std::string_view a_section)
			{
				auto&       l = *_lines;
				std::size_t i = 0;
				while (i < l.size()) {
					std::string sec;
					if (IsHeader(l[i], sec) && Same(sec, a_section)) {
						std::size_t end = i + 1;
						std::string next;
						while (end < l.size() && !IsHeader(l[end], next)) {
							++end;
						}
						l.erase(l.begin() + static_cast<std::ptrdiff_t>(i), l.begin() + static_cast<std::ptrdiff_t>(end));
						continue;
					}
					++i;
				}
			}

		private:
			friend class File;
			explicit Edit(std::vector<std::string>& a_lines) :
				_lines(&a_lines)
			{}
			std::vector<std::string>* _lines;
		};

		bool Change(const std::function<void(Edit&)>& a_edit)
		{
			std::lock_guard lk(_mtx);
			auto            lines = Read();
			Edit            e(lines);
			a_edit(e);
			const bool ok = Write(lines);
			_lines = std::move(lines);  // (what's in game matches what was asked for, even if the write failed)
			_loaded = true;
			return ok;
		}

		bool Set(std::string_view a_section, std::string_view a_key, std::string_view a_value)
		{
			return Change([&](Edit& e) { e.Set(a_section, a_key, a_value); });
		}
		bool Remove(std::string_view a_section, std::string_view a_key)
		{
			return Change([&](Edit& e) { e.Remove(a_section, a_key); });
		}
		bool RemoveSection(std::string_view a_section)
		{
			return Change([&](Edit& e) { e.RemoveSection(a_section); });
		}

		const std::string& LastError() const { return _error; }

	private:
		static std::string_view Trim(std::string_view s)
		{
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
				s.remove_prefix(1);
			}
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
				s.remove_suffix(1);
			}
			return s;
		}
		static bool Same(std::string_view a, std::string_view b)
		{
			a = Trim(a);
			b = Trim(b);
			return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
				return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
			});
		}
		static bool IsHeader(std::string_view a_line, std::string& a_section)
		{
			const auto t = Trim(a_line);
			if (t.size() < 2 || t.front() != '[') {
				return false;
			}
			const auto close = t.find(']');
			if (close == std::string_view::npos) {
				return false;
			}
			a_section = std::string(Trim(t.substr(1, close - 1)));
			return true;
		}
		static bool IsKey(std::string_view a_line, std::string& a_key)
		{
			const auto t = Trim(a_line);
			if (t.empty() || t.front() == ';' || t.front() == '#') {
				return false;
			}
			const auto eq = t.find('=');
			if (eq == std::string_view::npos || eq == 0) {
				return false;
			}
			a_key = std::string(Trim(t.substr(0, eq)));
			return !a_key.empty();
		}
		static std::string ValueOf(std::string_view a_line)
		{
			const auto eq = a_line.find('=');
			auto       v = Trim(eq == std::string_view::npos ? std::string_view{} : a_line.substr(eq + 1));
			if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
				v = v.substr(1, v.size() - 2);
			}
			return std::string(v);
		}
		// the line of a key (the first, as Windows reads it), or nothing
		static std::optional<std::size_t> Find(const std::vector<std::string>& a_lines, std::string_view a_section, std::string_view a_key)
		{
			bool in = false;
			for (std::size_t i = 0; i < a_lines.size(); ++i) {
				std::string sec, key;
				if (IsHeader(a_lines[i], sec)) {
					in = Same(sec, a_section);
				} else if (in && IsKey(a_lines[i], key) && Same(key, a_key)) {
					return i;
				}
			}
			return std::nullopt;
		}
		static void SetLine(std::vector<std::string>& a_lines, std::string_view a_section, std::string_view a_key, std::string a_line)
		{
			if (const auto at = Find(a_lines, a_section, a_key)) {
				a_lines[*at] = std::move(a_line);
				return;
			}
			// a new key goes after the last key of its section (the first such section), or in a new section at the end
			std::optional<std::size_t> head;
			for (std::size_t i = 0; i < a_lines.size() && !head; ++i) {
				std::string sec;
				if (IsHeader(a_lines[i], sec) && Same(sec, a_section)) {
					head = i;
				}
			}
			if (!head) {
				while (!a_lines.empty() && Trim(a_lines.back()).empty()) {
					a_lines.pop_back();
				}
				if (!a_lines.empty()) {
					a_lines.emplace_back();
				}
				a_lines.emplace_back("[" + std::string(Trim(a_section)) + "]");
				a_lines.push_back(std::move(a_line));
				return;
			}
			std::size_t last = *head;
			for (std::size_t i = *head + 1; i < a_lines.size(); ++i) {
				std::string sec, key;
				if (IsHeader(a_lines[i], sec)) {
					break;
				}
				if (IsKey(a_lines[i], key)) {
					last = i;
				}
			}
			a_lines.insert(a_lines.begin() + static_cast<std::ptrdiff_t>(last + 1), std::move(a_line));
		}

		void EnsureLoaded()
		{
			if (!_loaded) {
				_lines = Read();
				_loaded = true;
			}
		}
		std::vector<std::string> Read() const
		{
			std::vector<std::string> lines;
			std::ifstream            in(Path(), std::ios::binary);
			std::string              line;
			while (std::getline(in, line)) {
				if (!line.empty() && line.back() == '\r') {
					line.pop_back();
				}
				lines.push_back(std::move(line));
			}
			if (!lines.empty() && lines.front().rfind("\xEF\xBB\xBF", 0) == 0) {
				lines.front().erase(0, 3);  // (a UTF-8 mark at the start)
			}
			return lines;
		}
		bool Write(const std::vector<std::string>& a_lines)
		{
			const auto      path = Path();
			std::error_code ec;
			std::filesystem::create_directories(path.parent_path(), ec);
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			if (!out) {
				_error = "could not open " + path.string() + " for writing";
				return false;
			}
			for (const auto& l : a_lines) {
				out << l << "\r\n";
			}
			out.flush();
			if (!out) {
				_error = "could not write " + path.string();
				return false;
			}
			_error.clear();
			return true;
		}

		std::string              _name;
		std::vector<std::string> _lines;
		bool                     _loaded{ false };
		std::string              _error;
		mutable std::mutex       _mtx;
	};
}
