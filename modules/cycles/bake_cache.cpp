#include "bake_cache.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "cycles_settings.h"
#include "protocol/gcrs.h"

namespace {
struct Entry {
	String path;
	uint64_t modified;
	int64_t size;
	bool operator<(const Entry &p_other) const { return modified < p_other.modified; }
};

bool reserve_space(const String &p_directory, uint64_t p_limit, uint64_t p_required) {
	Ref<DirAccess> dir = DirAccess::open(p_directory);
	if (dir.is_null()) {
		return false;
	}
	uint64_t used = 0;
	Vector<Entry> files;
	for (const String &name : dir->get_files()) {
		if (name.length() != 69 || !name.ends_with(".gcrs") || !name.left(64).is_valid_hex_number(false) || dir->is_link(name)) {
			continue;
		}
		const String path = p_directory.path_join(name);
		const int64_t bytes = FileAccess::get_size(path);
		if (bytes > 0) {
			files.push_back({ path, FileAccess::get_modified_time(path), bytes });
			used += bytes;
		}
	}
	if (used + p_required > p_limit) {
		files.sort();
		for (const Entry &file : files) {
			if (DirAccess::remove_absolute(file.path) == OK) {
				used -= file.size;
				if (used + p_required <= p_limit) {
					break;
				}
			}
		}
	}
	return used + p_required <= p_limit && dir->get_space_left() > p_required + (64ull << 20);
}
} // namespace

void CyclesBakeCache::begin(const String &p_executable, const String &p_device, const void *p_snapshot, uint32_t p_bytes) {
	discard();
	limit = uint64_t(CLAMP(int(GLOBAL_GET(BAKE_CACHE_SETTING)), 0, 65536)) << 20;
	if (!limit) {
		return;
	}
	directory = ProjectSettings::get_singleton()->get_project_data_path().path_join("cycles_bakes");
	const String binary = FileAccess::get_sha256(p_executable);
	if (binary.is_empty() || DirAccess::make_dir_recursive_absolute(directory) != OK) {
		limit = 0;
		return;
	}
	const CharString backend = (binary + ":" + itos(gcrs::VERSION) + ":" + p_device).utf8();
	CryptoCore::SHA256Context hash;
	hash.start();
	hash.update(reinterpret_cast<const uint8_t *>(backend.get_data()), backend.length());
	hash.update(static_cast<const uint8_t *>(p_snapshot), p_bytes);
	hash.finish(scene_hash);
}

Ref<Image> CyclesBakeCache::lookup(const gcrs::RenderSettings &p_settings, gcrs::BakeMode p_mode, uint32_t p_samples, const void *p_table, uint32_t p_bytes) {
	discard();
	const uint32_t size = p_settings.frame_bytes();
	if (uint64_t(size) + 32 > limit) {
		return {};
	}
	CryptoCore::SHA256Context hash;
	hash.start();
	hash.update(scene_hash, sizeof(scene_hash));
	hash.update(reinterpret_cast<const uint8_t *>(&p_settings), sizeof(p_settings));
	hash.update(reinterpret_cast<const uint8_t *>(&p_mode), sizeof(p_mode));
	hash.update(reinterpret_cast<const uint8_t *>(&p_samples), sizeof(p_samples));
	hash.update(static_cast<const uint8_t *>(p_table), p_bytes);
	uint8_t key[32];
	hash.finish(key);
	pending = directory.path_join(String::hex_encode_buffer(key, 32) + ".gcrs");
	Ref<FileAccess> file = FileAccess::open(pending, FileAccess::READ);
	if (file.is_null() || file->get_length() != size + 32) {
		return {};
	}
	uint8_t expected[32], actual[32];
	Vector<uint8_t> pixels;
	if (file->get_buffer(expected, 32) != 32 || pixels.resize(size) != OK || file->get_buffer(pixels.ptrw(), size) != size) {
		return {};
	}
	CryptoCore::sha256(pixels.ptr(), size, actual);
	if (memcmp(expected, actual, 32) != 0) {
		WARN_PRINT("Ignoring corrupt Cycles cache entry: " + pending);
		return {};
	}
	print_verbose("Cycles bake cache hit: " + pending);
	discard();
	return Image::create_from_data(p_settings.width, p_settings.height, false, Image::FORMAT_RGBAF, pixels);
}

void CyclesBakeCache::store(const Ref<Image> &p_image) {
	if (pending.is_empty()) {
		return;
	}
	const String path = std::move(pending);
	discard();
	const uint64_t size = p_image->get_data_size();
	if (!reserve_space(directory, limit, size + 32)) {
		return;
	}
	const String temp = path + "." + itos(OS::get_singleton()->get_process_id()) + "." + Resource::generate_scene_unique_id() + ".tmp";
	Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE);
	if (file.is_null()) {
		return;
	}
	uint8_t digest[32];
	CryptoCore::sha256(p_image->ptr(), size, digest);
	const bool written = file->store_buffer(digest, 32) && file->store_buffer(p_image->ptr(), size);
	file.unref();
	if (!written || DirAccess::rename_absolute(temp, path) != OK) {
		DirAccess::remove_absolute(temp);
	}
}
