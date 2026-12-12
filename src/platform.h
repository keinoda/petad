// OS に依存する処理をまとめたもの。petad 本体（Windows・MSYS2 の clang）と、Linux での試験ビルドの両方で使う。
// 標準ライブラリと OS の API だけに依存する（やねうら王には依存しない）。
//
//   ファイル    : 64bit の seek、ディスクへの書き出し、上書きしない rename、空き容量
//   メモリ      : 自プロセスの確保量
//   共有メモリ  : 名前付きの領域（Windows はページファイル、POSIX は shm）
//   子プロセス  : 自分自身の exe を別プロセスとして起動し、時間切れ・メモリ上限つきで待つ
#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace petad {
namespace os {

inline double monotonic_seconds() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void sleep_ms(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// "2026-12-12T03:04:05Z"
inline std::string utc_now_iso() {
	const std::time_t t = std::time(nullptr);
	std::tm tm{};
#ifdef _WIN32
	gmtime_s(&tm, &t);
#else
	gmtime_r(&t, &tm);
#endif
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
	return buf;
}

inline std::string getenv_str(const char* name) {
	const char* v = std::getenv(name);
	return v ? std::string(v) : std::string();
}

inline uint64_t process_id() {
#ifdef _WIN32
	return uint64_t(GetCurrentProcessId());
#else
	return uint64_t(getpid());
#endif
}

// ---------------------------------------------------------------- files

// 2026-11-04 版と同じ経路で開く（Windows では path を wstring にして _wfopen）。
inline FILE* open_file(const std::string& path, const char* mode) {
#ifdef _WIN32
	const std::wstring wmode(mode, mode + std::strlen(mode));
	return _wfopen(std::filesystem::path(path).wstring().c_str(), wmode.c_str());
#else
	return std::fopen(path.c_str(), mode);
#endif
}

inline int seek64(FILE* f, int64_t offset, int whence) {
#ifdef _WIN32
	return _fseeki64(f, offset, whence);
#else
	return fseeko(f, off_t(offset), whence);
#endif
}

inline int64_t tell64(FILE* f) {
#ifdef _WIN32
	return _ftelli64(f);
#else
	return int64_t(ftello(f));
#endif
}

// バッファを OS へ渡し、ディスクへ書き出させる。成功なら true。
inline bool flush_to_disk(FILE* f) {
	if (std::fflush(f)) return false;
#ifdef _WIN32
	return _commit(_fileno(f)) == 0;
#else
	return fsync(fileno(f)) == 0;
#endif
}

// path の末尾へ data を1回の書き込みで足し、ディスクへ書き出させる（無ければ作る）。
// OS の追記モードを使うので、複数のプロセスが同じファイルへ足しても互いの行を壊さない。
inline bool append_to_file(const std::string& path, const std::string& data, std::string& error) {
#ifdef _WIN32
	HANDLE h = CreateFileW(std::filesystem::path(path).wstring().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) { error = "cannot open " + path + " (Windows error " + std::to_string(GetLastError()) + ")"; return false; }
	DWORD written = 0;
	const bool ok = WriteFile(h, data.data(), DWORD(data.size()), &written, nullptr) && written == data.size() && FlushFileBuffers(h);
	if (!ok) error = "cannot write " + path + " (Windows error " + std::to_string(GetLastError()) + ")";
	CloseHandle(h);
	return ok;
#else
	const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT, 0644);
	if (fd < 0) { error = "cannot open " + path + ": " + std::strerror(errno); return false; }
	const ssize_t n = ::write(fd, data.data(), data.size());
	bool ok = n == ssize_t(data.size());
	if (!ok) error = "cannot write " + path + ": " + (n < 0 ? std::strerror(errno) : "short write");
	if (ok && fsync(fd) != 0) { ok = false; error = "cannot flush " + path + ": " + std::strerror(errno); }
	if (::close(fd) != 0 && ok) { ok = false; error = "cannot close " + path; }
	return ok;
#endif
}

// to が既にあれば失敗する rename（同じボリューム内。to を上書きすることはない）。
inline bool rename_noreplace(const std::string& from, const std::string& to, std::string& error) {
#ifdef _WIN32
	if (MoveFileExW(std::filesystem::path(from).wstring().c_str(), std::filesystem::path(to).wstring().c_str(), MOVEFILE_WRITE_THROUGH)) return true;
	error = "rename failed (Windows error " + std::to_string(GetLastError()) + ")";
	return false;
#else
	// link は to があれば EEXIST で失敗する。成功したら元の名前を消す。
	if (link(from.c_str(), to.c_str()) != 0) { error = std::string("rename failed: ") + std::strerror(errno); return false; }
	unlink(from.c_str());
	return true;
#endif
}

// dir のあるボリュームの空き容量。分からなければ UINT64_MAX。
inline uint64_t free_disk_bytes(const std::string& dir) {
	std::error_code ec;
	const auto info = std::filesystem::space(std::filesystem::path(dir), ec);
	if (ec || info.available == static_cast<std::uintmax_t>(-1)) return UINT64_MAX;
	return uint64_t(info.available);
}

inline std::string exe_path() {
#ifdef _WIN32
	std::vector<wchar_t> buf(32768);
	const DWORD len = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
	if (!len || len >= buf.size()) return std::string();
	try { return std::filesystem::path(std::wstring(buf.data(), len)).string(); } catch (...) { return std::string(); }
#else
	std::vector<char> buf(8192);
	const ssize_t len = readlink("/proc/self/exe", buf.data(), buf.size() - 1);
	return len > 0 ? std::string(buf.data(), size_t(len)) : std::string();
#endif
}

inline std::string exe_dir() {
	const std::string p = exe_path();
	if (p.empty()) return std::string();
	try { return std::filesystem::path(p).parent_path().string(); } catch (...) { return std::string(); }
}

// 異常終了時に OS が確認の画面を出して止まらないようにする（無人運用で子プロセスが残り続けるのを防ぐ）。
inline void disable_crash_dialogs() {
#ifdef _WIN32
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#endif
}

// ---------------------------------------------------------------- memory

struct MemoryInfo {
	uint64_t private_bytes = 0, working_set = 0, peak_working_set = 0, peak_commit = 0;
};

inline MemoryInfo memory_info() {
	MemoryInfo m;
#ifdef _WIN32
	PROCESS_MEMORY_COUNTERS_EX pmc{};
	if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc))) {
		m.private_bytes = pmc.PrivateUsage; m.working_set = pmc.WorkingSetSize;
		m.peak_working_set = pmc.PeakWorkingSetSize; m.peak_commit = pmc.PeakPagefileUsage;
	}
#else
	// Linux の試験ビルド用の近似: private_bytes=VmData、peak_commit=VmPeak（仮想領域の最大）。
	if (FILE* f = std::fopen("/proc/self/status", "r")) {
		char line[256];
		while (std::fgets(line, sizeof(line), f)) {
			unsigned long long kb = 0;
			if (std::sscanf(line, "VmData: %llu", &kb) == 1) m.private_bytes = kb * 1024;
			else if (std::sscanf(line, "VmRSS: %llu", &kb) == 1) m.working_set = kb * 1024;
			else if (std::sscanf(line, "VmHWM: %llu", &kb) == 1) m.peak_working_set = kb * 1024;
			else if (std::sscanf(line, "VmPeak: %llu", &kb) == 1) m.peak_commit = kb * 1024;
		}
		std::fclose(f);
	}
#endif
	return m;
}

// ---------------------------------------------------------------- shared memory

// 名前付きの共有メモリ。作った側（create）が閉じると領域は消える（Windows は最後の handle、POSIX は unlink）。
class SharedMemory {
	void* view_ = nullptr;
	uint64_t size_ = 0;
	std::string name_;
	bool owner_ = false;
#ifdef _WIN32
	HANDLE handle_ = nullptr;
	static std::wstring wide_name(const std::string& name) { return L"Local\\" + std::wstring(name.begin(), name.end()); }
#else
	static std::string posix_name(const std::string& name) { return "/" + name; }
#endif

public:
	SharedMemory() = default;
	SharedMemory(const SharedMemory&) = delete;
	SharedMemory& operator=(const SharedMemory&) = delete;
	~SharedMemory() { close(); }

	void* data() const { return view_; }
	uint64_t size() const { return size_; }

	// 0 で埋めた読み書きできる領域を新しく作る。同じ名前が既にあれば失敗する。
	bool create(const std::string& name, uint64_t bytes, std::string& error) {
		close();
		if (!bytes) { error = "shared memory size is zero"; return false; }
#ifdef _WIN32
		handle_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(bytes >> 32), DWORD(bytes & 0xffffffffu), wide_name(name).c_str());
		const DWORD e = GetLastError();
		if (!handle_) { error = "CreateFileMapping failed (Windows error " + std::to_string(e) + ")"; return false; }
		if (e == ERROR_ALREADY_EXISTS) { CloseHandle(handle_); handle_ = nullptr; error = "shared memory name already exists"; return false; }
		view_ = MapViewOfFile(handle_, FILE_MAP_ALL_ACCESS, 0, 0, SIZE_T(bytes));
		if (!view_) { error = "MapViewOfFile failed (Windows error " + std::to_string(GetLastError()) + ")"; CloseHandle(handle_); handle_ = nullptr; return false; }
#else
		const int fd = shm_open(posix_name(name).c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
		if (fd < 0) { error = std::string("shm_open failed: ") + std::strerror(errno); return false; }
		// posix_fallocate で実際に確保する（足りなければここで失敗させ、後で SIGBUS にしない）。
		int rc = posix_fallocate(fd, 0, off_t(bytes));
		if (rc != 0) { error = std::string("shared memory allocation failed: ") + std::strerror(rc); ::close(fd); shm_unlink(posix_name(name).c_str()); return false; }
		void* p = mmap(nullptr, size_t(bytes), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		::close(fd);
		if (p == MAP_FAILED) { error = std::string("mmap failed: ") + std::strerror(errno); shm_unlink(posix_name(name).c_str()); return false; }
		view_ = p;
#endif
		size_ = bytes; name_ = name; owner_ = true;
		return true;
	}

	// 既にある領域を開く。writable でなければ読み取り専用で写す（書き込むと OS が止める）。
	bool open(const std::string& name, uint64_t bytes, bool writable, std::string& error) {
		close();
		if (!bytes) { error = "shared memory size is zero"; return false; }
#ifdef _WIN32
		const DWORD access = writable ? (FILE_MAP_READ | FILE_MAP_WRITE) : FILE_MAP_READ;
		handle_ = OpenFileMappingW(access, FALSE, wide_name(name).c_str());
		if (!handle_) { error = "OpenFileMapping failed (Windows error " + std::to_string(GetLastError()) + ")"; return false; }
		view_ = MapViewOfFile(handle_, access, 0, 0, SIZE_T(bytes));
		if (!view_) { error = "MapViewOfFile failed (Windows error " + std::to_string(GetLastError()) + ")"; CloseHandle(handle_); handle_ = nullptr; return false; }
#else
		const int fd = shm_open(posix_name(name).c_str(), writable ? O_RDWR : O_RDONLY, 0);
		if (fd < 0) { error = std::string("shm_open failed: ") + std::strerror(errno); return false; }
		struct stat st{};
		if (fstat(fd, &st) != 0 || uint64_t(st.st_size) < bytes) { error = "shared memory is smaller than expected"; ::close(fd); return false; }
		void* p = mmap(nullptr, size_t(bytes), writable ? (PROT_READ | PROT_WRITE) : PROT_READ, MAP_SHARED, fd, 0);
		::close(fd);
		if (p == MAP_FAILED) { error = std::string("mmap failed: ") + std::strerror(errno); return false; }
		view_ = p;
#endif
		size_ = bytes; name_ = name; owner_ = false;
		return true;
	}

	// 自プロセスの写しだけを外す。領域は残る（子プロセスが使っている間、親の仮想アドレスを空けるため）。
	void unmap() {
		if (!view_) return;
#ifdef _WIN32
		UnmapViewOfFile(view_);
#else
		munmap(view_, size_t(size_));
#endif
		view_ = nullptr;
	}

	// 外した写しを読み取り専用で写し直す。
	bool remap_readonly(std::string& error) {
		unmap();
#ifdef _WIN32
		if (!handle_) { error = "shared memory is closed"; return false; }
		view_ = MapViewOfFile(handle_, FILE_MAP_READ, 0, 0, SIZE_T(size_));
		if (!view_) { error = "MapViewOfFile failed (Windows error " + std::to_string(GetLastError()) + ")"; return false; }
#else
		if (name_.empty()) { error = "shared memory is closed"; return false; }
		const int fd = shm_open(posix_name(name_).c_str(), O_RDONLY, 0);
		if (fd < 0) { error = std::string("shm_open failed: ") + std::strerror(errno); return false; }
		void* p = mmap(nullptr, size_t(size_), PROT_READ, MAP_SHARED, fd, 0);
		::close(fd);
		if (p == MAP_FAILED) { error = std::string("mmap failed: ") + std::strerror(errno); return false; }
		view_ = p;
#endif
		return true;
	}

	void close() {
		unmap();
#ifdef _WIN32
		if (handle_) { CloseHandle(handle_); handle_ = nullptr; }
#else
		if (owner_ && !name_.empty()) shm_unlink(posix_name(name_).c_str());
#endif
		size_ = 0; name_.clear(); owner_ = false;
	}
};

// ---------------------------------------------------------------- child process

struct ChildOutcome {
	enum Kind { SPAWN_FAILED, EXITED, CRASHED, TIMED_OUT };
	Kind kind = SPAWN_FAILED;
	long long exit_code = -1;       // EXITED: 終了コード。CRASHED: Windows は例外コード、POSIX はシグナル番号
	uint64_t peak_memory = 0;       // 子の確保量の最大（Windows は commit。Linux は private の常駐量を約 20ms おきに見た最大）。分からなければ 0
	bool memory_limited = false;    // メモリ上限を実際に掛けられたか（掛けたことを確かめてから子を動かす）
	bool contained = false;         // 子を囲いに入れてから動かしたか（Windows は Job、POSIX は rlimit と親の死の通知）。false なら子は動いていない
	double seconds = 0;
	std::string detail;
};

struct ChildOptions {
	double timeout_s = 600;           // これを超えたら強制終了する
	uint64_t memory_limit = 0;        // 子が自分で確保できる量の上限。0 なら掛けない
	uint64_t shared_bytes = 0;        // 子が写す共有メモリの合計（POSIX ではアドレス空間の上限に足す）
	bool test_missing_exe = false;    // 試験用: 存在しない exe を起動しようとする（起動失敗の経路を通すため）
	bool test_limit_failure = false;  // 試験用: 囲い（Job / rlimit）を掛けるのに失敗したことにする（子を動かさない経路を通すため）
	bool test_trust_unverified_job = false; // 試験用（Windows）: Job の設定を読み戻して確かめる手順を省く。wine は読み戻しに 0 を返すので、
	                                        // これが無いと wine では子を一度も動かせない。memory_limited は false のままにする（確かめていないので）
};

#ifdef _WIN32
inline std::wstring quote_windows_arg(const std::wstring& a) {
	if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
	std::wstring r = L"\"";
	size_t backslashes = 0;
	for (wchar_t c : a) {
		if (c == L'\\') { ++backslashes; continue; }
		if (c == L'"') { r.append(backslashes * 2 + 1, L'\\'); r += L'"'; backslashes = 0; continue; }
		r.append(backslashes, L'\\'); backslashes = 0; r += c;
	}
	r.append(backslashes * 2, L'\\');
	r += L'"';
	return r;
}
#endif

// 自分自身の exe を args つきで起動し、終わるか時間切れになるまで待つ。
// 子は標準入出力を引き継がない（常駐プロセスの応答に混ざらない）。親が死ねば子も終わる。
// 上限（メモリ）と「親が死ねば終わる」設定を掛けられなかったときは、子を動かさずに SPAWN_FAILED を返す。
inline ChildOutcome run_self(const std::vector<std::string>& args, const ChildOptions& opt) {
	ChildOutcome out;
	const double t0 = monotonic_seconds();
	const double timeout = opt.timeout_s < 1 ? 1 : (opt.timeout_s > 86400 ? 86400 : opt.timeout_s);
#ifdef _WIN32
	std::vector<wchar_t> exe(32768);
	const DWORD len = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
	if (!len || len >= exe.size()) { out.detail = "GetModuleFileName failed"; return out; }
	if (opt.test_missing_exe) { const wchar_t* tail = L".missing"; for (DWORD i = 0; i <= 8; ++i) exe[len + i] = tail[i]; }
	std::wstring cmd = quote_windows_arg(std::wstring(exe.data()));
	for (const auto& a : args) cmd += L" " + quote_windows_arg(std::wstring(a.begin(), a.end()));
	std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
	cmdline.push_back(0);

	// 子は必ず Job に入れてから動かす。Job を作れない・上限を設定できない・子を入れられない・設定が効いていることを確かめられない、
	// のどれかが起きたら、子を一度も動かさずに終わらせて SPAWN_FAILED を返す（上限なしで高速版を動かすことはしない）。
	auto win_error = [](const char* what) { return std::string(what) + " failed (Windows error " + std::to_string(GetLastError()) + ")"; };
	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (!job) { out.detail = win_error("CreateJobObject") + "; the fast worker was not started"; return out; }
	// 上限は 64KiB の倍数へ切り上げて頼む。Windows は Job のメモリ上限をページ単位で持つので、半端な値を頼むと、
	// 読み戻した値が頼んだ値と食い違い、「効いていない」と見分けが付かなくなる。
	const uint64_t limit_unit = 65536;
	const uint64_t memory_limit = opt.memory_limit > ~uint64_t(0) - limit_unit ? opt.memory_limit : (opt.memory_limit + limit_unit - 1) / limit_unit * limit_unit;
	const DWORD want_flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION | (memory_limit ? JOB_OBJECT_LIMIT_PROCESS_MEMORY : 0);
	// 読み戻しで必ず確かめるもの: 親が消えたら子も終わること、メモリ上限。（未処理例外での終了は、効かなくても制限時間で止まる。）
	const DWORD must_flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | (memory_limit ? JOB_OBJECT_LIMIT_PROCESS_MEMORY : 0);
	{
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
		limit.BasicLimitInformation.LimitFlags = want_flags;
		if (memory_limit) limit.ProcessMemoryLimit = SIZE_T(memory_limit);
		if (memory_limit && uint64_t(limit.ProcessMemoryLimit) != memory_limit) {
			out.detail = "the memory limit does not fit this platform; the fast worker was not started";
			CloseHandle(job);
			return out;
		}
		if (opt.test_limit_failure || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit))) {
			out.detail = (opt.test_limit_failure ? std::string("SetInformationJobObject failed (injected by test hook)") : win_error("SetInformationJobObject")) + "; the fast worker was not started";
			CloseHandle(job);
			return out;
		}
	}
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(exe.data(), cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
		out.detail = win_error("CreateProcess");
		CloseHandle(job);
		return out;
	}
	// ここから先で失敗したら、止めたままの子を終わらせる（まだ1命令も動いていない）。
	auto abandon = [&](const std::string& why) {
		TerminateProcess(pi.hProcess, 0xFFFF0002u);
		WaitForSingleObject(pi.hProcess, 30000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(job);
		out.detail = why + "; the fast worker was terminated before it ran";
		out.seconds = monotonic_seconds() - t0;
		return out;
	};
	if (!AssignProcessToJobObject(job, pi.hProcess)) return abandon(win_error("AssignProcessToJobObject"));
	{
		// 設定が実際に効いていること（子がこの Job の中にいて、上限が頼んだ値であること）を読み戻して確かめる。
		BOOL inside = FALSE;
		if (!IsProcessInJob(pi.hProcess, job, &inside) || !inside) return abandon("the fast worker is not inside its job object");
		if (!opt.test_trust_unverified_job) {
			JOBOBJECT_EXTENDED_LIMIT_INFORMATION now{};
			if (!QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &now, sizeof(now), nullptr)) return abandon(win_error("QueryInformationJobObject"));
			if ((now.BasicLimitInformation.LimitFlags & must_flags) != must_flags)
				return abandon("the job object did not keep the requested limits (flags " + std::to_string(now.BasicLimitInformation.LimitFlags) + ", wanted " + std::to_string(must_flags) + ")");
			// 上限は、頼んだ値より緩くなく、1 単位（64KiB）より厳しくもないこと。
			const uint64_t got = uint64_t(now.ProcessMemoryLimit);
			if (memory_limit && (got == 0 || got > memory_limit || memory_limit - got >= limit_unit))
				return abandon("the job object did not keep the requested memory limit (" + std::to_string(got) + " bytes, wanted " + std::to_string(memory_limit) + ")");
		}
	}
	out.contained = true;
	out.memory_limited = memory_limit != 0 && !opt.test_trust_unverified_job;
	if (ResumeThread(pi.hThread) == DWORD(-1)) { out.contained = false; out.memory_limited = false; return abandon(win_error("ResumeThread")); }
	const DWORD waited = WaitForSingleObject(pi.hProcess, DWORD(timeout * 1000.0));
	if (waited == WAIT_OBJECT_0) {
		DWORD code = 0;
		GetExitCodeProcess(pi.hProcess, &code);
		out.exit_code = (long long)code;
		out.kind = code >= 0xC0000000u ? ChildOutcome::CRASHED : ChildOutcome::EXITED;
	} else {
		TerminateJobObject(job, 0xFFFF0001u);
		TerminateProcess(pi.hProcess, 0xFFFF0001u);
		WaitForSingleObject(pi.hProcess, 30000);
		out.kind = ChildOutcome::TIMED_OUT;
		out.exit_code = -1;
	}
	PROCESS_MEMORY_COUNTERS pmc{};
	if (GetProcessMemoryInfo(pi.hProcess, &pmc, sizeof(pmc))) out.peak_memory = pmc.PeakPagefileUsage;
	{
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
		if (QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info), nullptr) && info.PeakProcessMemoryUsed > out.peak_memory)
			out.peak_memory = info.PeakProcessMemoryUsed;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	CloseHandle(job);
#else
	std::string exe = exe_path();
	if (exe.empty()) { out.detail = "cannot find own executable"; return out; }
	if (opt.test_missing_exe) exe += ".missing";
	if (::access(exe.c_str(), X_OK) != 0) { out.detail = "cannot execute " + exe + ": " + std::strerror(errno); return out; }
	std::vector<std::string> owned;
	owned.push_back(exe);
	owned.insert(owned.end(), args.begin(), args.end());
	std::vector<char*> argv;
	for (auto& s : owned) argv.push_back(&s[0]);
	argv.push_back(nullptr);
	// 子は、上限（rlimit）と「親が消えたら終わる」設定を掛け終えてから exec する。どれかに失敗したら exec せずに終わり、
	// 理由をこのパイプで親へ返す（exec に成功するとパイプは自動で閉じ、親は EOF を読む）。上限なしで高速版を動かすことはしない。
	int report[2] = {-1, -1};
	if (::pipe(report) != 0) { out.detail = std::string("pipe failed: ") + std::strerror(errno); return out; }
	::fcntl(report[0], F_SETFD, FD_CLOEXEC);
	::fcntl(report[1], F_SETFD, FD_CLOEXEC);
	const pid_t parent_pid = getpid();
	const pid_t pid = fork();
	if (pid < 0) { out.detail = std::string("fork failed: ") + std::strerror(errno); ::close(report[0]); ::close(report[1]); return out; }
	if (pid == 0) {
		::close(report[0]);
		auto give_up = [&](int step) {
			const int msg[2] = {step, errno};
			const ssize_t w = ::write(report[1], msg, sizeof(msg));
			(void)w;
			_exit(126);
		};
		// 標準入出力は /dev/null にする。stderr は試験で診断を読めるように残す。
		const int devnull = ::open("/dev/null", O_RDWR);
		if (devnull >= 0) { dup2(devnull, 0); dup2(devnull, 1); if (devnull > 2) ::close(devnull); }
		if (opt.test_limit_failure) { errno = EPERM; give_up(1); }
		if (opt.memory_limit) {
			const rlim_t cap = rlim_t(opt.memory_limit + opt.shared_bytes + (uint64_t(512) << 20));
			struct rlimit rl{cap, cap}, now{};
			if (setrlimit(RLIMIT_AS, &rl) != 0) give_up(1);
			if (getrlimit(RLIMIT_AS, &now) != 0 || now.rlim_cur != cap) { errno = EINVAL; give_up(1); }
		}
		struct rlimit core{0, 0};
		setrlimit(RLIMIT_CORE, &core);
#ifdef __linux__
		// 親が先に消えたら子も終わる（Windows では Job の KILL_ON_JOB_CLOSE が同じ役目）。
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) give_up(2);
		if (getppid() != parent_pid) { errno = ESRCH; give_up(2); } // 設定する前に親が消えていた
#endif
		execv(exe.c_str(), argv.data());
		give_up(3);
	}
	::close(report[1]);
	{
		int msg[2] = {0, 0};
		ssize_t got = 0;
		do { got = ::read(report[0], msg, sizeof(msg)); } while (got < 0 && errno == EINTR);
		::close(report[0]);
		if (got != 0) {
			// 子は exec していない（高速版は動いていない）。
			int st = 0;
			kill(pid, SIGKILL);
			while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
			const char* step = got == ssize_t(sizeof(msg)) ? (msg[0] == 1 ? "setting the memory limit" : msg[0] == 2 ? "arming the parent-death signal" : "exec") : "reporting its start";
			out.detail = std::string(step) + " failed" + (got == ssize_t(sizeof(msg)) ? std::string(": ") + std::strerror(msg[1]) : std::string())
				+ (opt.test_limit_failure ? " (injected by test hook)" : "") + "; the fast worker was not started";
			out.seconds = monotonic_seconds() - t0;
			return out;
		}
	}
	out.contained = true;
	out.memory_limited = opt.memory_limit != 0;
	int status = 0;
	struct rusage usage{};
	unsigned backoff = 1;
	bool timed_out = false;
#ifdef __linux__
	// 子が自分で確保した量（private の常駐量 RssAnon）を、待つ間に標本で取って最大を残す。
	// wait4 の ru_maxrss は使えない: fork した時点の「親の写し」の常駐量を含むので、親が大きいと子の値にならない。
	auto sample_memory = [&]() {
		char path[64];
		std::snprintf(path, sizeof(path), "/proc/%lld/status", (long long)pid);
		if (FILE* f = std::fopen(path, "r")) {
			char line[256];
			while (std::fgets(line, sizeof(line), f)) {
				unsigned long long kb = 0;
				if (std::sscanf(line, "RssAnon: %llu", &kb) == 1) { if (kb * 1024 > out.peak_memory) out.peak_memory = kb * 1024; break; }
			}
			std::fclose(f);
		}
	};
#else
	auto sample_memory = []() {};
#endif
	for (;;) {
		sample_memory();
		const pid_t r = wait4(pid, &status, WNOHANG, &usage);
		if (r == pid) break;
		if (r < 0 && errno != EINTR) { out.detail = std::string("wait failed: ") + std::strerror(errno); kill(pid, SIGKILL); return out; }
		if (monotonic_seconds() - t0 > timeout) {
			kill(pid, SIGKILL);
			while (wait4(pid, &status, 0, &usage) < 0 && errno == EINTR) {}
			timed_out = true;
			break;
		}
		sleep_ms(backoff);
		if (backoff < 20) backoff *= 2;
	}
#ifndef __linux__
	out.peak_memory = uint64_t(usage.ru_maxrss) * 1024;
#endif
	if (timed_out) { out.kind = ChildOutcome::TIMED_OUT; out.exit_code = -1; }
	else if (WIFEXITED(status)) { out.kind = ChildOutcome::EXITED; out.exit_code = WEXITSTATUS(status); if (out.exit_code == 127) out.detail = "exec may have failed (exit code 127)"; }
	else if (WIFSIGNALED(status)) { out.kind = ChildOutcome::CRASHED; out.exit_code = WTERMSIG(status); }
	else { out.kind = ChildOutcome::CRASHED; out.exit_code = -1; }
#endif
	out.seconds = monotonic_seconds() - t0;
	return out;
}

} // namespace os
} // namespace petad
