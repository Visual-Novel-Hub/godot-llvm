#include "tools.h"

#include "core/crypto/crypto_core.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>

#ifdef MACOS_ENABLED
#ifdef GODOT_LLVM_WORKER
#include "../worker/protocol.h"
#endif

#include <crt_externs.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <cstdio>
#endif

namespace shader_tools {
String locate(const char *built) {
	const String path = String::utf8(built);
	const String shipped = OS::get_singleton()->get_executable_path().get_base_dir().path_join(path.get_file());
	return FileAccess::exists(shipped) ? shipped : path;
}

namespace {
using Digest = std::array<uint8_t, 32>;

// Hash the exact tool input, including target and optimization flags.
// Two identical frontend modules can have different unused descriptors.
bool fingerprint(const String &tool, const List<String> &args, const uint8_t *bytes, size_t size, unsigned version, Digest &key) {
	CryptoCore::SHA256Context hash;
	auto append = [&](const String &s) {
		auto text = s.utf8();
		return hash.update(reinterpret_cast<const uint8_t *>(text.get_data()), text.length() + 1);
	};
	if (hash.start() != OK || append(tool) != OK) {
		return false;
	}
	for (const String &arg : args) {
		if (append(arg) != OK) {
			return false;
		}
	}
	return hash.update(reinterpret_cast<const uint8_t *>(&version), sizeof(version)) == OK &&
			hash.update(reinterpret_cast<const uint8_t *>(&size), sizeof(size)) == OK &&
			hash.update(bytes, size) == OK && hash.finish(key.data()) == OK;
}

#ifdef MACOS_ENABLED
#ifdef GODOT_LLVM_WORKER
const CharString &worker_path() {
	static const CharString path = locate(GODOT_LLVM_WORKER).utf8();
	return path;
}

bool trace_workers() {
	const char *trace = std::getenv("GODOT_LLVM_SHADER_TRACE");
	return trace && strcmp(trace, "1") == 0;
}

#endif

// Avoid an extra shell for each backend step. Give the child a clean
// signal mask even when the calling editor worker blocks signals.
bool spawn_tool(pid_t &child, char **argv, int fd, bool worker = false) {
	posix_spawn_file_actions_t actions;
	if (posix_spawn_file_actions_init(&actions)) {
		return false;
	}
	posix_spawnattr_t attr;
	if (posix_spawnattr_init(&attr)) {
		posix_spawn_file_actions_destroy(&actions);
		return false;
	}
	sigset_t mask;
	sigemptyset(&mask);
	bool started = posix_spawnattr_setsigmask(&attr, &mask) == 0 &&
			posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT) == 0 &&
			posix_spawn_file_actions_adddup2(&actions, fd, STDOUT_FILENO) == 0 &&
			posix_spawn_file_actions_adddup2(&actions, fd, worker ? STDIN_FILENO : STDERR_FILENO) == 0 &&
			posix_spawn(&child, argv[0], &actions, &attr, argv, *_NSGetEnviron()) == 0;
	posix_spawnattr_destroy(&attr);
	posix_spawn_file_actions_destroy(&actions);
	return started;
}

#ifdef GODOT_LLVM_WORKER
// On a fatal backend error, discard the connection and use the CLI for
// diagnostics. Never retry a message on a partially read stream.
struct Worker {
	pid_t child = -1;
	int socket = -1;

	bool start() {
		static std::atomic_bool unavailable{ false };
		int pair[2];
		if (unavailable || socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
			return false;
		}
		int on = 1;
		CharString path = worker_path();
		char *argv[] = { path.ptrw(), nullptr };
		bool ok = setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) == 0 &&
				spawn_tool(child, argv, pair[1], true);
		close(pair[1]);
		if (!ok) {
			close(pair[0]);
			return false;
		}
		socket = pair[0];
		// Avoid relaunching a helper with missing dynamic libraries for
		// every stage. An individual shader failure can still be recovered.
		uint32_t version;
		if (!read_all(&version, sizeof(version)) || version != shader_worker::version) {
			unavailable = true;
			stop();
			return false;
		}
		if (trace_workers()) {
			fprintf(stderr, "godot-llvm worker ready\n");
		}
		return true;
	}

	void stop() {
		if (socket < 0) {
			return;
		}
		shutdown(socket, SHUT_RDWR);
		close(socket);
		socket = -1;
		while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
		}
	}

	~Worker() { stop(); }

	bool read_all(void *data, size_t remaining) {
		auto p = static_cast<uint8_t *>(data);
		while (remaining) {
			auto received = recv(socket, p, remaining, MSG_WAITALL);
			if (received < 0 && errno == EINTR) {
				continue;
			}
			if (received <= 0) {
				return false;
			}
			p += received;
			remaining -= received;
		}
		return true;
	}

	bool write_all(const void *data, size_t remaining) {
		auto p = static_cast<const uint8_t *>(data);
		while (remaining) {
			auto sent = send(socket, p, remaining, 0);
			if (sent < 0 && errno == EINTR) {
				continue;
			}
			if (sent <= 0) {
				return false;
			}
			p += sent;
			remaining -= sent;
		}
		return true;
	}

	bool run(const std::string &options, const uint8_t *bytes, size_t size, std::vector<uint32_t> *words) {
		if (size > shader_worker::max_payload || options.size() > shader_worker::max_flags || (socket < 0 && !start())) {
			return false;
		}
		uint32_t header[] = { uint32_t(size), uint32_t(options.size()) };
		uint32_t n;
		if (write_all(header, sizeof(header)) && write_all(options.data(), header[1]) && write_all(bytes, header[0]) &&
				read_all(&n, sizeof(n))) {
			if (!words && !n) {
				return true;
			}
			if (words && n >= 20 && n <= shader_worker::max_payload && n % 4 == 0) {
				words->resize(n / 4);
				if (read_all(words->data(), n)) {
					return true;
				}
			}
		}
		stop();
		return false;
	}
};

// Each socket has a single owner while the helper processes a request.
// Take the first idle worker to avoid waiting behind large compute stages.
struct WorkerPool {
	static constexpr size_t capacity = 8;
	Worker workers[capacity];
	Worker *available[capacity];
	size_t count = 0;
	std::mutex mutex;
	std::condition_variable ready;

	WorkerPool() {
		for (auto &worker : workers) {
			available[count++] = &worker;
		}
	}

	bool run(const std::string &options, const uint8_t *bytes, size_t size, std::vector<uint32_t> *words) {
		std::unique_lock lock(mutex);
		ready.wait(lock, [this] { return count > 0; });
		Worker *worker = available[--count];
		lock.unlock();
		bool ok = worker->run(options, bytes, size, words);
		lock.lock();
		available[count++] = worker;
		lock.unlock();
		ready.notify_one();
		return ok;
	}
};
#endif
#endif

bool execute(const String &tool, const List<String> &args, String &log) {
#ifdef MACOS_ENABLED
	std::vector<CharString> strings{ tool.utf8() };
	for (const String &arg : args) {
		strings.push_back(arg.utf8());
	}
	std::vector<char *> argv;
	for (auto &s : strings) {
		argv.push_back(s.ptrw());
	}
	argv.push_back(nullptr);
	auto *capture = tmpfile();
	if (capture) {
		pid_t child;
		if (spawn_tool(child, argv.data(), fileno(capture))) {
			int status = 0;
			pid_t waited;
			do {
				waited = waitpid(child, &status, 0);
			} while (waited < 0 && errno == EINTR);
			const bool ok = waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
			if (!ok) {
				rewind(capture);
				char line[1024];
				if (fgets(line, sizeof(line), capture)) {
					log = String::utf8(line);
				}
			}
			fclose(capture);
			return ok;
		}
		fclose(capture);
	}
#endif
	int status = -1;
	return OS::get_singleton()->execute(tool, args, &log, &status, true) == OK && status == 0;
}

struct Slot {
	std::mutex mutex;
	Digest key{};
	bool valid = false;
	std::vector<uint32_t> words;
};
} // namespace

bool Tools::run(const String &tool, const List<String> &options, const uint8_t *bytes, size_t size, std::vector<uint32_t> *result) {
	// Bound retained payload to 128 MiB. Concurrent requests for identical
	// stages wait for the first worker. Never cache a failed tool invocation.
	static Slot slots[4096];
	Digest key;
	const bool cacheable = fingerprint(tool, options, bytes, size, version, key);
	Slot *slot = nullptr;
	std::unique_lock<std::mutex> lock;
	if (cacheable) {
		slot = &slots[decode_uint16(key.data()) % std::size(slots)];
		lock = std::unique_lock(slot->mutex);
		if (slot->valid && slot->key == key) {
			if (result) {
				*result = slot->words;
			}
			return true;
		}
	}

	if (!invoke(tool, options, bytes, size, result)) {
		return false;
	}
	if (slot && (!result || result->size() <= 8192)) {
		slot->key = key;
		slot->valid = true;
		if (result) {
			slot->words = *result;
		}
	}
	return true;
}

bool Tools::invoke(const String &tool, const List<String> &options, const uint8_t *bytes, size_t size, std::vector<uint32_t> *result) {
#ifdef GODOT_LLVM_WORKER
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_LLVM_SHADER_WORKER") != "0" && access(worker_path().get_data(), X_OK) == 0;
	if (enabled) {
		std::string flags;
		for (const String &option : options) {
			flags += option.utf8().get_data();
			flags += '\0';
		}
		// Bound memory independently of the size of Godot's thread pool.
		static WorkerPool pool;
		// spirv-opt's input aliases *result. Keep it intact for the CLI if
		// the helper dies partway through its reply or sends a bad header.
		std::vector<uint32_t> reply;
		if (pool.run(flags, bytes, size, result ? &reply : nullptr) &&
				(!result || (reply[0] == 0x07230203 && reply[1] == version))) {
			if (result) {
				result->swap(reply);
			}
			return true;
		}
		if (trace_workers()) {
			fprintf(stderr, "godot-llvm worker failed, running %s directly\n", tool.get_file().utf8().get_data());
		}
	}
#endif

	// Serialize the first lookup of Godot's lazily initialized macOS temp path.
	static const auto temp_dir = OS::get_singleton()->get_temp_path();
	if (temp_dir.is_empty()) {
		error = "temporary directory";
		return false;
	}
	if (input.is_null()) {
		static std::atomic_uint serial{ 0 };
		String prefix = "godot-llvm-" + itos(serial++);
		Error err;
		// Open both to read. With safe save, a file opened to write has another
		// name until it closes, and create_temp would delete only that name.
		input = FileAccess::create_temp(FileAccess::READ, prefix, "bin", false, &err);
		output = FileAccess::create_temp(FileAccess::READ, prefix, "spv", false, &err);
		if (input.is_null() || output.is_null()) {
			error = "temporary file";
			return false;
		}
		input->close();
		output->close();
	}
	auto src = input->get_path_absolute(), dst = output->get_path_absolute();
	{
		auto file = FileAccess::open(src, FileAccess::WRITE);
		if (file.is_null() || !file->store_buffer(bytes, size)) {
			error = "cannot write shader input";
			return false;
		}
	}
	List<String> args(options);
	args.push_back(src);
	if (result) {
		args.push_back("-o");
		args.push_back(dst);
	}
	String log;
	if (!execute(tool, args, log)) {
		error = (tool.get_file() + " failed " + log.get_slice("\n", 0).left(200)).utf8().get_data();
		return false;
	}
	if (result) {
		auto data = FileAccess::get_file_as_bytes(dst);
		if (data.size() < 20 || data.size() % 4 || decode_uint32(data.ptr()) != 0x07230203) {
			error = "SPIR-V header";
			return false;
		}
		if (decode_uint32(data.ptr() + 4) != version) {
			error = "SPIR-V version mismatch";
			return false;
		}
		result->resize(data.size() / sizeof(uint32_t));
		memcpy(result->data(), data.ptr(), data.size());
	}
	return true;
}
} // namespace shader_tools
