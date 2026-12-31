#include "cycles_client.h"
#include "bake_cache.h"

#include "core/os/os.h"
#include "protocol/gcrs.h"
#include "protocol/scene_io.h"
#include "scene/main/node.h"
#include "scene_export.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef WINDOWS_ENABLED
#include "core/templates/local_vector.h"

#include <windows.h>
#undef ERROR
#else
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
#endif

namespace {
using gcrs::Message;
using gcrs::Type;
using gcrs::SHARED_BYTES;

#ifdef WINDOWS_ENABLED
struct ScopedHandle {
	HANDLE handle;

	~ScopedHandle() {
		if (handle && handle != INVALID_HANDLE_VALUE) {
			CloseHandle(handle);
		}
	}
};

DWORD spawn_server(HANDLE &r_process, HANDLE &r_pipe, void *&r_mapping, const String &p_executable, uint64_t p_nonce) {
	// Connect both ends here. No name is passed to the server, and a competing
	// local connection causes launch to fail rather than becoming our peer.
	const String name = "\\\\.\\pipe\\gcrs-" + String::num_uint64(p_nonce, 16);
	r_pipe = CreateNamedPipeW((LPCWSTR)name.utf16().ptr(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
			PIPE_TYPE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 16384, 16384, 0, nullptr);
	if (r_pipe == INVALID_HANDLE_VALUE) {
		return GetLastError();
	}
	ScopedHandle server{ CreateFileW((LPCWSTR)name.utf16().ptr(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
			FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr) };
	if (server.handle == INVALID_HANDLE_VALUE) {
		return GetLastError();
	}
	ULONG peer = 0;
	if (!GetNamedPipeClientProcessId(r_pipe, &peer) || peer != GetCurrentProcessId()) {
		return ERROR_ACCESS_DENIED;
	}
	ScopedHandle shared{ CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, SHARED_BYTES, nullptr) };
	if (!shared.handle) {
		return GetLastError();
	}
	r_mapping = MapViewOfFile(shared.handle, FILE_MAP_WRITE, 0, 0, SHARED_BYTES);
	if (!r_mapping) {
		return GetLastError();
	}

	// The handles keep their numeric values in the child. Restrict inheritance
	// to exactly these two, independent of other editor subsystems.
	HANDLE handles[] = { server.handle, shared.handle };
	const String path = p_executable.replace("/", "\\");
	const String command = "\"" + path + "\" --serve " + String::num_uint64(uintptr_t(server.handle)) +
			" " + String::num_uint64(uintptr_t(shared.handle));
	STARTUPINFOEXW startup{};
	startup.StartupInfo.cb = sizeof(startup);
	SIZE_T size = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
	if (!size) {
		return GetLastError();
	}
	LocalVector<uint8_t, SIZE_T> storage;
	storage.resize(size);
	startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.ptr());
	if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
		return GetLastError();
	}
	PROCESS_INFORMATION child{};
	DWORD error = ERROR_SUCCESS;
	if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr) ||
			!SetHandleInformation(server.handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
			!SetHandleInformation(shared.handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
			!CreateProcessW((LPCWSTR)path.utf16().ptr(), (LPWSTR)command.utf16().ptrw(), nullptr, nullptr, TRUE,
					EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr, &startup.StartupInfo, &child)) {
		error = GetLastError();
	} else {
		CloseHandle(child.hThread);
		r_process = child.hProcess;
	}
	DeleteProcThreadAttributeList(startup.lpAttributeList);
	return error;
}
#else
struct ScopedFD {
	int fd = -1;

	~ScopedFD() {
		if (fd >= 0) {
			close(fd);
		}
	}

	// Neither dup2 source may be overwritten by the other file action.
	bool prepare_source() {
		if (fd > gcrs::FRAME_FD) {
			return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
		}
		int source = fcntl(fd, F_DUPFD_CLOEXEC, gcrs::FRAME_FD + 1);
		if (source < 0) {
			return false;
		}
		close(fd);
		fd = source;
		return true;
	}
};

int spawn_server(pid_t &r_pid, const String &p_executable, int p_socket, int p_frame) {
	posix_spawnattr_t attr;
	int error = posix_spawnattr_init(&attr);
	if (error) {
		return error;
	}
	posix_spawn_file_actions_t actions;
	error = posix_spawn_file_actions_init(&actions);
	if (error) {
		posix_spawnattr_destroy(&attr);
		return error;
	}
	error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
	if (!error) {
		error = posix_spawn_file_actions_adddup2(&actions, p_socket, gcrs::CONTROL_FD);
	}
	if (!error) {
		error = posix_spawn_file_actions_adddup2(&actions, p_frame, gcrs::FRAME_FD);
	}
	if (!error) {
		CharString path = p_executable.utf8();
		char serve[] = "--serve";
		char *args[] = { path.ptrw(), serve, nullptr };
		pid_t child;
		error = posix_spawn(&child, args[0], &actions, &attr, args, environ);
		if (!error) {
			r_pid = child;
		}
	}
	posix_spawn_file_actions_destroy(&actions);
	posix_spawnattr_destroy(&attr);
	return error;
}

void reap_child(void *p_context) {
	pid_t child = (pid_t)(intptr_t)p_context;
	while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
	}
}
#endif
} // namespace

struct CyclesClient::Impl {
	State state = OFFLINE;
	String status = "Offline";
	Vector<Device> devices;
	float progress = 0;
	Ref<Image> frame;
	gcrs::RenderSettings frame_settings;
	Ref<Image> preview;
	uint32_t preview_samples = 0;
	bool viewport = false;
	bool preview_failed = false;

#ifdef WINDOWS_ENABLED
	HANDLE process = nullptr;
	HANDLE pipe = INVALID_HANDLE_VALUE;
	void *mapping = nullptr;

	bool connected() const { return pipe != INVALID_HANDLE_VALUE; }
	bool running() const { return process != nullptr; }
#else
	pid_t pid = -1;
	int socket_fd = -1;
	void *mapping = MAP_FAILED;

	bool connected() const { return socket_fd >= 0; }
	bool running() const { return pid > 0; }
#endif
	uint64_t deadline = 0;
	uint64_t session = 0;
	uint64_t last_job = 0;
	uint64_t active_job = 0;
	uint64_t scene_id = 1;
	uint64_t revision = 1;
	gcrs::SceneData snapshot;
	String executable;
	CyclesBakeCache bake_cache;
	uint32_t bake_prefix = 0;
	uint32_t bake_device = 0;
	String transfer_status;
	bool hello_received = false;
	Message incoming;
	size_t received = 0;
	// Two controls may cross the previous terminal event, followed by
	// RENDER, PAUSE, CANCEL and SHUTDOWN before another reply is needed.
	static constexpr unsigned QUEUE_SIZE = 6;
	Message outgoing[QUEUE_SIZE];
	unsigned head = 0;
	unsigned queued = 0;
	size_t sent = 0;

	void disconnect() {
#ifdef WINDOWS_ENABLED
		if (connected()) {
			CloseHandle(pipe);
			pipe = INVALID_HANDLE_VALUE;
		}
		if (mapping) {
			UnmapViewOfFile(mapping);
			mapping = nullptr;
		}
#else
		if (socket_fd >= 0) {
			close(socket_fd);
			socket_fd = -1;
		}
		if (mapping != MAP_FAILED) {
			munmap(mapping, SHARED_BYTES);
			mapping = MAP_FAILED;
		}
#endif
		devices.clear();
		bake_prefix = 0;
		bake_cache.discard();
		preview.unref();
		preview_samples = 0;
		viewport = false;
		preview_failed = false;
		snapshot = {};
		scene_id = revision = 1;
		transfer_status = String();
		active_job = 0;
		progress = 0;
		hello_received = false;
		received = 0;
		queued = 0;
		sent = 0;
	}

	void terminate() {
		disconnect();
#ifdef WINDOWS_ENABLED
		if (process) {
			TerminateProcess(process, 1);
			CloseHandle(process);
			process = nullptr;
		}
#else
		if (pid > 0) {
			// A driver may delay exit even after SIGKILL. Never join it on the editor thread.
			kill(pid, SIGKILL);
			dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), (void *)(intptr_t)pid, reap_child);
			pid = -1;
		}
#endif
	}

	void fail(const String &p_reason) {
		terminate();
		state = FAILED;
		status = p_reason;
		ERR_PRINT("Cycles: " + status);
	}

#ifdef WINDOWS_ENABLED
	void system_error(const String &p_action, DWORD p_error) {
		fail(vformat("%s (Windows error %d)", p_action, p_error));
	}
#else
	void system_error(const String &p_action, int p_error = errno) {
		fail(p_action + ": " + String::utf8(strerror(p_error)));
	}
#endif

	void flush() {
		while (queued) {
			const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&outgoing[head]);
#ifdef WINDOWS_ENABLED
			DWORD count = 0;
			if (!WriteFile(pipe, bytes + sent, DWORD(sizeof(Message) - sent), &count, nullptr)) {
				system_error("Cannot send to render server", GetLastError());
				return;
			}
			if (!count) {
				return; // PIPE_NOWAIT, buffer full.
			}
#else
			ssize_t count = send(socket_fd, bytes + sent, sizeof(Message) - sent, 0);
			if (count < 0) {
				if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
					system_error("Cannot send to render server");
				}
				return;
			}
			if (count == 0) {
				fail("Render server disconnected while sending");
				return;
			}
#endif
			sent += count;
			if (sent == sizeof(Message)) {
				sent = 0;
				head = (head + 1) % QUEUE_SIZE;
				queued--;
			}
		}
	}

	void request(Type p_type, uint64_t p_job = 0, uint32_t p_device = 0, uint32_t p_samples = 0, uint32_t p_bytes = 0, bool p_reuse_bake = false) {
		if (queued == QUEUE_SIZE) {
			fail("Render server command queue overflow");
			return;
		}
		Message &message = outgoing[(head + queued) % QUEUE_SIZE];
		message.type = p_type;
		message.session = session;
		message.job = p_job;
		message.scene = p_job ? scene_id : 1;
		message.revision = p_job ? revision : 1;
		message.bytes = p_bytes;
		message.device = p_device;
		message.samples = p_samples;
		message.progress = p_reuse_bake ? gcrs::REUSE_BAKE_SCENE : 0;
		queued++;
		flush();
	}

	bool has_device(uint32_t p_device) const {
		for (const Device &device : devices) {
			if (device.id == p_device) {
				return true;
			}
		}
		return false;
	}

	void handshake(const Message &p_message) {
		if (!hello_received && p_message.type == Type::HELLO) {
			hello_received = true;
			status = "Querying render devices";
			request(Type::CAPABILITIES);
		} else if (hello_received && p_message.type == Type::DEVICE) {
			if (p_message.device < gcrs::CPU || p_message.device > gcrs::OPTIX || has_device(p_message.device) || !p_message.text[0]) {
				fail("Invalid render device description");
				return;
			}
			devices.push_back({ p_message.device, String::utf8(p_message.text) });
		} else if (hello_received && p_message.type == Type::READY) {
			if (devices.is_empty()) {
				fail("No render devices available");
				return;
			}
			state = READY;
			status = "Ready";
		} else {
			fail("Unexpected render server handshake");
		}
	}

	void handle(const Message &p_message) {
		if (!gcrs::valid(p_message, session)) {
			fail("Invalid or incompatible render server message");
			return;
		}
		if (p_message.type == Type::ERROR) {
			fail(p_message.text[0] ? String::utf8(p_message.text) : String("Render server error"));
			return;
		}
		if (state == STOPPING) {
			if (p_message.type == Type::BYE) {
				disconnect();
			}
			return;
		}
		if (state == STARTING && p_message.job == 0) {
			handshake(p_message);
			return;
		}
		if (!p_message.job) {
			fail("Unexpected render server response");
			return;
		}
		if (p_message.job != active_job) {
			return;
		}
		if (p_message.scene != scene_id || p_message.revision != revision) {
			fail("Unexpected scene revision in render response");
			return;
		}
		switch (p_message.type) {
			case Type::STARTED:
				if (scene_id != 1) {
					transfer_status = String::utf8(p_message.text) + " | " + transfer_status;
				}
				if (state == RENDERING) {
					status = viewport ? String("Cycles | Sampling viewport") : String("Rendering");
				}
				return;
			case Type::PREVIEW: {
				const auto &settings = snapshot.settings;
				if (!viewport || p_message.device > 1 || p_message.bytes != settings.frame_bytes() / 2 || p_message.progress > 10000) {
					fail("Invalid viewport frame");
					return;
				}
				// Cancellation returns the buffer at CANCELED. No need to copy a discarded frame.
				if (state == CANCELING) {
					return;
				}
				Vector<uint8_t> pixels;
				pixels.resize(p_message.bytes);
				const uint32_t stride = settings.width * 8;
				const uint8_t *src = static_cast<const uint8_t *>(mapping) + p_message.device * p_message.bytes;
				uint8_t *dst = pixels.ptrw();
				for (uint32_t y = 0; y < settings.height; y++) {
					memcpy(dst + y * stride, src + (settings.height - 1 - y) * stride, stride);
				}
				request(Type::CONSUMED, active_job);
				if (state == FAILED) {
					return;
				}
				preview = Image::create_from_data(settings.width, settings.height, false, Image::FORMAT_RGBAH, pixels);
				preview_samples = p_message.samples;
				progress = p_message.progress / 10000.0f;
				status = vformat("Cycles | %d x %d | %d spp | %s", settings.width, settings.height, p_message.samples, transfer_status);
			} return;
			case Type::PROGRESS:
				if (p_message.progress > 10000) {
					fail("Invalid render progress");
					return;
				}
				progress = p_message.progress / 10000.0f;
				return;
			case Type::PAUSED:
				if (state == PAUSING) {
					state = PAUSED;
					status = "Paused";
				}
				return;
			case Type::RESUMED:
				if (state == RESUMING) {
					state = RENDERING;
					status = "Rendering";
				}
				return;
			case Type::FINISHED: {
				if (viewport) {
					if (p_message.bytes) {
						fail("Unexpected final viewport payload");
						return;
					}
					progress = 1;
					status += " | Converged";
					break;
				}
				if (p_message.bytes != snapshot.settings.frame_bytes()) {
					fail("Invalid render frame size");
					return;
				}
				Vector<uint8_t> pixels;
				pixels.resize(p_message.bytes);
				memcpy(pixels.ptrw(), mapping, p_message.bytes);
				frame_settings = snapshot.settings;
				frame = Image::create_from_data(frame_settings.width, frame_settings.height, false, Image::FORMAT_RGBAF, pixels);
				if (state != CANCELING) {
					bake_cache.store(frame);
				}
				progress = 1;
				status = scene_id == 1 ? String("Render finished") : "Render finished | " + transfer_status;
			} break;
			case Type::CANCELED:
				preview_samples = 0;
				progress = 0;
				status = "Render canceled";
				break;
			case Type::FAILED:
				// The server may have rejected a snapshot before committing it.
				preview_failed = viewport;
				preview_samples = 0;
				preview.unref();
				snapshot = {};
				progress = 0;
				status = p_message.text[0] ? String::utf8(p_message.text) : String("Render failed");
				ERR_PRINT("Cycles: " + status);
				break;
			default:
				fail("Unexpected render job response");
				return;
		}
		bake_cache.discard();
		// Completion may have crossed a pause, resume or cancel in flight.
		active_job = 0;
		state = READY;
	}

	void poll() {
		flush();
		// Bound per-frame work even if the server sends progress continuously.
		for (int i = 0; i < 64 && connected(); i++) {
			uint8_t *bytes = reinterpret_cast<uint8_t *>(&incoming);
#ifdef WINDOWS_ENABLED
			DWORD count = 0;
			if (!ReadFile(pipe, bytes + received, DWORD(sizeof(Message) - received), &count, nullptr)) {
				const DWORD error = GetLastError();
				if (error != ERROR_NO_DATA || WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
					system_error("Cannot receive from render server", error);
				}
				break;
			}
#else
			ssize_t count = recv(socket_fd, bytes + received, sizeof(Message) - received, 0);
			if (count < 0) {
				if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
					system_error("Cannot receive from render server");
				}
				break;
			}
#endif
			if (count == 0) {
				fail("Render server disconnected unexpectedly");
				return;
			}
			received += count;
			if (received == sizeof(Message)) {
				received = 0;
				handle(incoming);
			}
		}
		if (state == STOPPING && !connected()) {
#ifdef WINDOWS_ENABLED
			if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
				DWORD result = 0;
				const bool clean = GetExitCodeProcess(process, &result) && result == 0;
				CloseHandle(process);
				process = nullptr;
				if (!clean) {
#else
			int result = 0;
			pid_t child = waitpid(pid, &result, WNOHANG);
			if (child > 0 || (child < 0 && errno != EINTR)) {
				pid = -1;
				if (child < 0 || !WIFEXITED(result) || WEXITSTATUS(result) != 0) {
#endif
					fail("Render server did not exit cleanly");
				} else {
					state = OFFLINE;
					status = "Offline";
				}
				return;
			}
		}
		if ((state == STARTING || state == STOPPING) && OS::get_singleton()->get_ticks_msec() >= deadline) {
			fail(state == STARTING ? "Render server startup timed out" : "Render server shutdown timed out");
		}
	}
};

CyclesClient::CyclesClient() {
	impl = memnew(Impl);
}

CyclesClient::~CyclesClient() {
	impl->terminate();
	memdelete(impl);
}

void CyclesClient::start(const String &p_executable) {
	if (impl->state != OFFLINE && impl->state != FAILED) {
		return;
	}
	impl->executable = p_executable;
	if (p_executable.is_empty()) {
		impl->fail("Missing render server executable path");
		return;
	}
#ifdef WINDOWS_ENABLED
	uint64_t random[2];
	do {
		if (OS::get_singleton()->get_entropy(reinterpret_cast<uint8_t *>(random), sizeof(random)) != OK) {
			impl->fail("Cannot generate render server session");
			return;
		}
	} while (!random[0]);
	impl->session = random[0];
	const DWORD error = spawn_server(impl->process, impl->pipe, impl->mapping, p_executable, random[1]);
	if (error) {
		impl->system_error("Cannot launch render server " + p_executable, error);
		return;
	}
#else
	int sockets[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) {
		impl->system_error("Cannot create render server socket pair");
		return;
	}
	impl->socket_fd = sockets[0];
	ScopedFD server{ sockets[1] };
	int enabled = 1;
	if (fcntl(impl->socket_fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(impl->socket_fd, F_SETFL, O_NONBLOCK) < 0 ||
			setsockopt(impl->socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0 ||
			setsockopt(server.fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0 || !server.prepare_source()) {
		impl->system_error("Cannot configure render server sockets");
		return;
	}

	char name[32];
	snprintf(name, sizeof(name), "/gcrs-%08x%08x", arc4random(), arc4random());
	ScopedFD shared{ shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600) };
	if (shared.fd < 0) {
		impl->system_error("Cannot create shared render frame");
		return;
	}
	if (shm_unlink(name) < 0 || !shared.prepare_source() || ftruncate(shared.fd, SHARED_BYTES) < 0) {
		impl->system_error("Cannot prepare shared render frame");
		return;
	}
	impl->mapping = mmap(nullptr, SHARED_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, shared.fd, 0);
	if (impl->mapping == MAP_FAILED) {
		impl->system_error("Cannot map shared render frame");
		return;
	}
	int error = spawn_server(impl->pid, p_executable, server.fd, shared.fd);
	if (error) {
		impl->system_error("Cannot launch render server " + p_executable, error);
		return;
	}
	do {
		arc4random_buf(&impl->session, sizeof(impl->session));
	} while (!impl->session);
#endif
	impl->state = STARTING;
	impl->status = "Starting render server";
	impl->deadline = OS::get_singleton()->get_ticks_msec() + 30000;
	impl->request(Type::HELLO);
}

void CyclesClient::stop() {
	if (impl->state == OFFLINE || impl->state == STOPPING) {
		return;
	}
	if (impl->state == FAILED) {
		impl->state = OFFLINE;
		impl->status = "Offline";
		return;
	}
	impl->state = STOPPING;
	impl->status = "Stopping render server";
	impl->deadline = OS::get_singleton()->get_ticks_msec() + 5000;
	impl->request(Type::SHUTDOWN);
}

void CyclesClient::poll() {
	if (impl->running()) {
		impl->poll();
	}
}

void CyclesClient::render(uint32_t p_device, uint32_t p_samples) {
	render_scene(p_device, p_samples, nullptr, nullptr, gcrs::CALIBRATION);
}

const gcrs::RenderSettings &CyclesClient::get_frame_settings() const {
	return impl->frame_settings;
}

Ref<Image> CyclesClient::take_preview() {
	return std::move(impl->preview);
}

uint32_t CyclesClient::get_preview_samples() const {
	return impl->preview_samples;
}

bool CyclesClient::preview_failed() const {
	return impl->preview_failed;
}

void CyclesClient::render_scene(uint32_t p_device, uint32_t p_samples, Node *p_root, Camera3D *p_camera, const gcrs::RenderSettings &p_settings, Mode p_mode) {
	if (impl->state != READY) {
		return;
	}
	if (!impl->has_device(p_device) || p_samples == 0 || p_samples > gcrs::MAX_SAMPLES) {
		impl->status = "Invalid render device or sample count";
		ERR_PRINT("Cycles: " + impl->status);
		return;
	}
	if (!p_settings.valid()) {
		impl->status = "Invalid Cycles render settings";
		return;
	}
	gcrs::Transfer transfer;
	gcrs::SceneData next;
	next.settings = p_settings;
	gcrs::SceneWriter writer(impl->mapping, transfer);
	if (p_mode == Mode::CAMERA_ONLY) {
		ERR_FAIL_COND(!p_root || impl->scene_id != uint64_t(p_root->get_instance_id()));
		cycles_export_camera(p_camera, next);
		ERR_FAIL_COND(!writer.write_camera(next.settings, next.camera));
		impl->snapshot.settings = next.settings;
		impl->snapshot.camera = next.camera;
		impl->revision = impl->last_job + 1;
		impl->transfer_status = vformat("Camera %d B", transfer.bytes);
	} else if (p_root) {
		String error;
		String warnings;
		if (!cycles_export_scene(p_root, p_camera, next, error, warnings)) {
			impl->status = error;
			ERR_PRINT("Cycles: " + error);
			return;
		}
		if (!warnings.is_empty()) {
			WARN_PRINT("Cycles: " + warnings);
		}
		const uint64_t id = p_root->get_instance_id();
		const gcrs::SceneData empty;
		if (!writer.write(next, id == impl->scene_id ? impl->snapshot : empty)) {
			impl->status = "Scene exceeds the 256 MiB synchronization limit";
			ERR_PRINT("Cycles: " + impl->status);
			return;
		}
		impl->scene_id = id;
		impl->revision = impl->last_job + 1;
		impl->transfer_status = vformat("%d instances | uploaded %d/%d surfaces, %d/%d textures | %s",
				int64_t(next.instances.size()), transfer.meshes, int64_t(next.surfaces.size()),
				transfer.textures, int64_t(next.textures.size()), String::humanize_size(transfer.bytes));
	} else {
		impl->scene_id = impl->revision = 1;
	}
	if (p_mode != Mode::CAMERA_ONLY) {
		impl->snapshot = std::move(next);
	}
	impl->viewport = p_mode != Mode::STILL;
	impl->preview_failed = false;
	impl->preview_samples = 0;
	impl->preview.unref();
	impl->active_job = ++impl->last_job;
	impl->progress = 0;
	impl->state = RENDERING;
	impl->status = "Starting render";
	const Type command = p_mode == Mode::CAMERA_ONLY ? Type::VIEW_CAMERA : (impl->viewport ? Type::VIEWPORT : Type::RENDER);
	impl->request(command, impl->active_job, p_device, p_samples, transfer.bytes);
}

bool CyclesClient::begin_bake(uint32_t p_device, gcrs::SceneData &&p_scene) {
	ERR_FAIL_COND_V(impl->state != READY || impl->bake_prefix, false);
	if (!impl->has_device(p_device)) {
		impl->status = "Selected Cycles bake device is unavailable";
		return false;
	}
	// Resource instance IDs change on reload. Bind the immutable scene by
	// table index instead so identical material graphs hash identically.
	for (size_t i = 0; i < p_scene.surfaces.size(); i++) {
		p_scene.surfaces[i].mesh = i + 1;
	}
	HashMap<gcrs::Id, gcrs::Id> ids;
	for (size_t i = 0; i < p_scene.textures.size(); i++) {
		ids.insert(p_scene.textures[i].id, i + 1);
		p_scene.textures[i].id = i + 1;
	}
	if (p_scene.world.panorama) {
		p_scene.world.panorama = ids[p_scene.world.panorama];
	}
	for (auto &m : p_scene.materials) {
		for (auto *id : { &m.base_map, &m.roughness_map, &m.metallic_map, &m.emission_map, &m.normal_map }) {
			if (*id) {
				*id = ids[*id];
			}
		}
	}
	gcrs::Transfer transfer;
	if (!gcrs::SceneWriter(impl->mapping, transfer).write(p_scene, {})) {
		impl->status = "Bake geometry and textures exceed the 256 MiB scene limit";
		return false;
	}
	p_scene = {};
	impl->bake_prefix = transfer.bytes;
	impl->bake_device = p_device;
	for (const Device &device : impl->devices) {
		if (device.id == p_device) {
			impl->bake_cache.begin(impl->executable, itos(device.id) + ":" + device.name, impl->mapping, transfer.bytes);
			break;
		}
	}
	impl->scene_id = 2;
	return true;
}

bool CyclesClient::bake(uint32_t p_samples, const gcrs::RenderSettings &p_settings, const std::vector<gcrs::BakeTarget> &p_targets, gcrs::BakeMode p_mode, const std::vector<gcrs::Vec3> &p_probes) {
	ERR_FAIL_COND_V(impl->state != READY || !impl->bake_prefix, false);
	gcrs::Transfer transfer;
	gcrs::SceneWriter writer(impl->mapping, transfer);
	const uint32_t prefix = impl->bake_prefix;
	if (!(p_mode == gcrs::BakeMode::Probes ? writer.write_bake(p_settings, prefix, p_probes) : writer.write_bake(p_settings, prefix, p_targets))) {
		impl->status = "Bake targets exceed the shared scene limit";
		return false;
	}
	impl->snapshot.settings = p_settings;
	if (p_mode == gcrs::BakeMode::Directional) {
		impl->snapshot.settings.height *= 4;
	}
	impl->frame.unref();
	impl->frame = impl->bake_cache.lookup(impl->snapshot.settings, p_mode, p_samples, static_cast<const uint8_t *>(impl->mapping) + prefix, transfer.bytes - prefix);
	if (impl->frame.is_valid()) {
		impl->progress = 1;
		impl->frame_settings = impl->snapshot.settings;
		impl->status = "Cycles bake cache hit";
		return true;
	}
	impl->revision = impl->active_job = ++impl->last_job;
	impl->viewport = false;
	impl->progress = 0;
	impl->state = RENDERING;
	impl->transfer_status = String::humanize_size(transfer.bytes);
	const Type command = Type(uint32_t(Type::LIGHTMAP) + uint32_t(p_mode));
	impl->bake_prefix = sizeof(gcrs::RenderSettings);
	impl->request(command, impl->active_job, impl->bake_device, p_samples, transfer.bytes, prefix == sizeof(gcrs::RenderSettings));
	return impl->state == RENDERING;
}

bool CyclesClient::render_face(uint32_t p_device, uint32_t p_samples, gcrs::SceneData &p_scene, bool p_first) {
	ERR_FAIL_COND_V(impl->state != READY, false);
	gcrs::Transfer transfer;
	gcrs::SceneWriter writer(impl->mapping, transfer);
	if (!(p_first ? writer.write(p_scene, {}) : writer.write_camera(p_scene.settings, p_scene.camera))) {
		impl->status = "Reflection geometry and textures exceed the 256 MiB scene limit";
		return false;
	}
	impl->snapshot.settings = p_scene.settings;
	impl->scene_id = 2;
	impl->revision = impl->active_job = ++impl->last_job;
	impl->frame.unref();
	impl->progress = 0;
	impl->state = RENDERING;
	impl->request(p_first ? Type::RENDER : Type::STILL_CAMERA, impl->active_job, p_device, p_samples, transfer.bytes);
	return impl->state == RENDERING;
}

void CyclesClient::pause() {
	if (impl->state == RENDERING) {
		impl->state = PAUSING;
		impl->status = "Pausing";
		impl->request(Type::PAUSE, impl->active_job);
	}
}

void CyclesClient::resume() {
	if (impl->state == PAUSED) {
		impl->state = RESUMING;
		impl->status = "Resuming";
		impl->request(Type::RESUME, impl->active_job);
	}
}

void CyclesClient::cancel() {
	if (impl->active_job && impl->state != CANCELING && impl->state != STOPPING) {
		impl->state = CANCELING;
		impl->status = "Canceling";
		impl->request(Type::CANCEL, impl->active_job);
	}
}

CyclesClient::State CyclesClient::get_state() const {
	return impl->state;
}

const Vector<CyclesClient::Device> &CyclesClient::get_devices() const {
	return impl->devices;
}

const char *CyclesClient::get_device_backend(uint32_t p_device) {
	switch (p_device) {
		case gcrs::CPU:
			return "CPU";
		case gcrs::METAL:
			return "Metal";
		case gcrs::CUDA:
			return "CUDA";
		case gcrs::OPTIX:
			return "OptiX";
		default:
			ERR_FAIL_V_MSG("", "Unknown Cycles render device.");
	}
}

float CyclesClient::get_progress() const {
	return impl->progress;
}

String CyclesClient::get_status() const {
	return impl->status;
}

Ref<Image> CyclesClient::get_frame() const {
	return impl->frame;
}
