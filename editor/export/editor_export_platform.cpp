/**************************************************************************/
/*  editor_export_platform.cpp                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "editor_export_platform.h"
#include "editor_export_platform.compat.inc"

#include "core/config/project_settings.h"
#include "core/core_bind.h"
#include "core/crypto/crypto_core.h"
#include "core/extension/gdextension.h"
#include "core/io/delta_encoding.h"
#include "core/io/dir_access.h"
#include "core/io/file_access_encrypted.h"
#include "core/io/file_access_pack.h" // PACK_HEADER_MAGIC, PACK_FORMAT_VERSION
#include "core/io/image.h"
#include "core/io/image_loader.h"
#include "core/io/resource_importer.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/io/resource_uid.h"
#include "core/io/zip_io.h"
#include "core/math/random_pcg.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/os/shared_object.h"
#include "core/string/string_builder.h"
#include "core/string/translation.h"
#include "core/version.h"
#include "editor/editor_node.h"
#include "editor/editor_string_names.h"
#include "editor/export/editor_export.h"
#include "editor/export/editor_export_plugin.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/file_system/editor_paths.h"
#include "editor/script/script_editor_plugin.h"
#include "editor/settings/editor_settings.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/rich_text_label.h"
#include "scene/main/node.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/texture.h"

#ifdef RD_ENABLED
#include "scene/2d/gpu_particles_2d.h"
#include "scene/resources/material.h"
#ifndef _3D_DISABLED
#include "scene/3d/gpu_particles_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/multimesh_instance_3d.h"
#include "scene/main/scene_pipeline_samples.h"
#include "scene/resources/3d/sprite_pipeline.h"
#endif
#include "servers/rendering/renderer_rd/shader_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#endif

class EditorExportSaveProxy {
	HashSet<String> saved_paths;
	EditorExportPlatform::SaveFileFunction save_func;
	bool tracking_saves = false;

public:
	bool has_saved(const String &p_path) const { return saved_paths.has(p_path); }

	Error save_file(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const EditorExportPlatform::SaveFileInfo &p_info, const Vector<uint8_t> &p_data) {
		if (tracking_saves) {
			saved_paths.insert(p_info.path.simplify_path().trim_prefix("res://"));
		}

		return save_func(p_preset, p_userdata, p_info, p_data);
	}

	EditorExportSaveProxy(EditorExportPlatform::SaveFileFunction p_save_func, bool p_track_saves) :
			save_func(p_save_func), tracking_saves(p_track_saves) {}
};

static int _get_pad(int p_alignment, int p_n) {
	int rest = p_n % p_alignment;
	int pad = 0;
	if (rest > 0) {
		pad = p_alignment - rest;
	};

	return pad;
}

static constexpr int PCK_PADDING = 16;

Ref<Image> EditorExportPlatform::_load_icon_or_splash_image(const String &p_path, Error *r_error) const {
	Ref<Image> image;

	if (!p_path.is_empty() && ResourceLoader::exists(p_path) && !ResourceLoader::get_resource_type(p_path).is_empty()) {
		Ref<Texture2D> texture = ResourceLoader::load(p_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE, r_error);
		if (texture.is_valid()) {
			image = texture->get_image();
			if (image.is_valid() && image->is_compressed()) {
				image->decompress();
			}
		}
	}
	if (image.is_null()) {
		image.instantiate();
		Error err = ImageLoader::load_image(p_path, image);
		if (r_error) {
			*r_error = err;
		}
	}
	return image;
}

bool EditorExportPlatform::fill_log_messages(RichTextLabel *p_log, Error p_err) {
	bool has_messages = false;

	int msg_count = get_message_count();

	p_log->add_text(TTR("Project export for platform:") + " ");
	p_log->add_image(get_logo(), 16 * EDSCALE, 16 * EDSCALE, Color(1.0, 1.0, 1.0), INLINE_ALIGNMENT_CENTER);
	p_log->add_text(" ");
	p_log->add_text(get_name());
	p_log->add_text(" - ");
	if (p_err == OK && get_worst_message_type() < EditorExportPlatform::EXPORT_MESSAGE_ERROR) {
		if (get_worst_message_type() >= EditorExportPlatform::EXPORT_MESSAGE_WARNING) {
			p_log->add_image(p_log->get_editor_theme_icon(SNAME("StatusWarning")), 16 * EDSCALE, 16 * EDSCALE, Color(1.0, 1.0, 1.0), INLINE_ALIGNMENT_CENTER);
			p_log->add_text(" ");
			p_log->add_text(TTR("Completed with warnings."));
			has_messages = true;
		} else {
			p_log->add_image(p_log->get_editor_theme_icon(SNAME("StatusSuccess")), 16 * EDSCALE, 16 * EDSCALE, Color(1.0, 1.0, 1.0), INLINE_ALIGNMENT_CENTER);
			p_log->add_text(" ");
			p_log->add_text(TTR("Completed successfully."));
			if (msg_count > 0) {
				has_messages = true;
			}
		}
	} else {
		p_log->add_image(p_log->get_editor_theme_icon(SNAME("StatusError")), 16 * EDSCALE, 16 * EDSCALE, Color(1.0, 1.0, 1.0), INLINE_ALIGNMENT_CENTER);
		p_log->add_text(" ");
		p_log->add_text(TTR("Failed."));
		has_messages = true;
	}
	p_log->add_newline();

	if (msg_count > 0) {
		p_log->push_table(2);
		p_log->set_table_column_expand(0, false);
		p_log->set_table_column_expand(1, true);
		for (int m = 0; m < msg_count; m++) {
			EditorExportPlatform::ExportMessage msg = get_message(m);
			Color color = p_log->get_theme_color(SceneStringName(font_color), SNAME("Label"));
			Ref<Texture> icon;

			switch (msg.msg_type) {
				case EditorExportPlatform::EXPORT_MESSAGE_INFO: {
					color = p_log->get_theme_color(SceneStringName(font_color), EditorStringName(Editor)) * Color(1, 1, 1, 0.6);
				} break;
				case EditorExportPlatform::EXPORT_MESSAGE_WARNING: {
					icon = p_log->get_editor_theme_icon(SNAME("Warning"));
					color = p_log->get_theme_color(SNAME("warning_color"), EditorStringName(Editor));
				} break;
				case EditorExportPlatform::EXPORT_MESSAGE_ERROR: {
					icon = p_log->get_editor_theme_icon(SNAME("Error"));
					color = p_log->get_theme_color(SNAME("error_color"), EditorStringName(Editor));
				} break;
				default:
					break;
			}

			p_log->push_cell();
			p_log->add_text("\t");
			if (icon.is_valid()) {
				p_log->add_image(icon);
			}
			p_log->pop();

			p_log->push_cell();
			p_log->push_color(color);
			p_log->add_text(vformat("[%s]: %s", msg.category, msg.text));
			p_log->pop();
			p_log->pop();
		}
		p_log->pop();
		p_log->add_newline();
	} else if (p_err != OK) {
		// We failed but don't show any user-facing messages. This is bad and should not
		// be allowed, but just in case this happens, let's give the user something at least.
		p_log->push_table(2);
		p_log->set_table_column_expand(0, false);
		p_log->set_table_column_expand(1, true);

		{
			Color color = p_log->get_theme_color(SNAME("error_color"), EditorStringName(Editor));
			Ref<Texture> icon = p_log->get_editor_theme_icon(SNAME("Error"));

			p_log->push_cell();
			p_log->add_text("\t");
			if (icon.is_valid()) {
				p_log->add_image(icon);
			}
			p_log->pop();

			p_log->push_cell();
			p_log->push_color(color);
			p_log->add_text(vformat("[%s]: %s", TTR("Unknown Error"), vformat(TTR("Export failed with error code %d."), p_err)));
			p_log->pop();
			p_log->pop();
		}

		p_log->pop();
		p_log->add_newline();
	}

	p_log->add_newline();

	return has_messages;
}

Error EditorExportPlatform::_extract_android_assets(const String &p_bundle_path, String &r_pck_path, String &r_temp_dir) {
	Error err = OK;

	Ref<FileAccess> io_fa;
	zlib_filefunc_def io = zipio_create_io(&io_fa);
	unzFile zip_file = unzOpen2(p_bundle_path.utf8().get_data(), &io);
	if (!zip_file) {
		return ERR_FILE_CANT_OPEN;
	}

	const char *pck_name = "assets.sparsepck";
	String pck_base_dir;

	int ret = unzGoToFirstFile(zip_file);
	while (ret == UNZ_OK) {
		unz_file_info64 file_info = {};
		char file_name_buf[16384];
		ret = unzGetCurrentFileInfo64(zip_file, &file_info, file_name_buf, sizeof(file_name_buf), nullptr, 0, nullptr, 0);
		if (ret != UNZ_OK) {
			break;
		}

		String file_name = String::utf8(file_name_buf);
		if (file_name.ends_with(pck_name)) {
			pck_base_dir = file_name.trim_suffix(pck_name);
			break;
		}

		ret = unzGoToNextFile(zip_file);
	}

	if (ret != UNZ_OK || pck_base_dir.is_empty()) {
		unzClose(zip_file);
		return ERR_FILE_UNRECOGNIZED;
	}

	Ref<DirAccess> temp_dir = DirAccess::create_temp("export_patch_base", true, &err);
	if (err != OK) {
		unzClose(zip_file);
		return err;
	}

	String temp_dir_path = temp_dir->get_current_dir();

	ret = unzGoToFirstFile(zip_file);
	while (ret == UNZ_OK) {
		unz_file_info64 zip_file_info = {};
		char file_name_buf[16384];
		if (unzGetCurrentFileInfo64(zip_file, &zip_file_info, file_name_buf, sizeof(file_name_buf), nullptr, 0, nullptr, 0) != UNZ_OK) {
			err = ERR_FILE_CORRUPT;
			break;
		}

		String file_name = String::utf8(file_name_buf);
		if (!file_name.begins_with(pck_base_dir)) {
			ret = unzGoToNextFile(zip_file);
			continue;
		}

		String file_path_relative = file_name.trim_prefix(pck_base_dir).simplify_path();
		if (file_path_relative.is_empty()) {
			ret = unzGoToNextFile(zip_file);
			continue;
		}

		String file_output_path = temp_dir_path.path_join(file_path_relative);
		err = DirAccess::make_dir_recursive_absolute(file_output_path.get_base_dir());
		if (err != OK) {
			break;
		}

		if (unzOpenCurrentFile(zip_file) != UNZ_OK) {
			err = ERR_FILE_CANT_OPEN;
			break;
		}

		LocalVector<uint8_t> uncomp_data;
		uncomp_data.resize(zip_file_info.uncompressed_size);
		int read_bytes = unzReadCurrentFile(zip_file, uncomp_data.ptr(), uncomp_data.size());
		unzCloseCurrentFile(zip_file);

		if (read_bytes < 0 || read_bytes != (int)uncomp_data.size()) {
			err = ERR_FILE_CANT_READ;
			break;
		}

		Ref<FileAccess> temp_file = FileAccess::open(file_output_path, FileAccess::WRITE, &err);
		if (err != OK) {
			break;
		}

		if (!temp_file->store_buffer(uncomp_data.ptr(), uncomp_data.size())) {
			err = ERR_FILE_CANT_WRITE;
			break;
		}

		ret = unzGoToNextFile(zip_file);
	}

	unzClose(zip_file);

	r_pck_path = temp_dir_path.path_join(pck_name);
	r_temp_dir = temp_dir_path;

	return err;
}

Error EditorExportPlatform::_load_patches(const Ref<EditorExportPreset> &p_preset, const Vector<String> &p_patches) {
	if (!p_patches.is_empty()) {
		for (const String &path : p_patches) {
			String pck_path = path;

			if (path.ends_with(".apk") || path.ends_with(".aab")) {
				String temp_dir;
				Error err = _extract_android_assets(path, pck_path, temp_dir);
				if (err != OK) {
					_unload_patches();
					add_message(EXPORT_MESSAGE_ERROR, TTR("Patch Creation"), vformat(TTR("Could not extract assets from Android bundle \"%s\", due to error \"%s\"."), path, error_names[err]));
					return err;
				}

				patch_temp_dirs.push_back(temp_dir);
			}

			Error err = PackedData::get_singleton()->add_pack(pck_path, true, 0, p_preset->resolve_script_encryption_key());
			if (err != OK) {
				_unload_patches();
				add_message(EXPORT_MESSAGE_ERROR, TTR("Patch Creation"), vformat(TTR("Could not load patch pack with path \"%s\"."), pck_path));
				return err;
			}
		}
	}

	return OK;
}

void EditorExportPlatform::_unload_patches() {
	PackedData::get_singleton()->clear();

	for (const String &temp_dir : patch_temp_dirs) {
		Ref<DirAccess> temp_dir_da = DirAccess::open(temp_dir);
		if (temp_dir_da.is_valid()) {
			temp_dir_da->erase_contents_recursive();
			temp_dir_da->remove(temp_dir);
		}
	}

	patch_temp_dirs.clear();
}

Error EditorExportPlatform::_encrypt_and_store_data(Ref<FileAccess> p_fd, const Ref<EditorExportPreset> &p_preset, const String &p_path, const Vector<uint8_t> &p_data, bool &r_encrypt) {
	r_encrypt = false;

	if (p_preset->get_enc_pck()) {
		for (const String &filter : p_preset->get_enc_in_filters()) {
			if (p_path.matchn(filter) || p_path.trim_prefix("res://").matchn(filter)) {
				r_encrypt = true;
				break;
			}
		}

		for (const String &filter : p_preset->get_enc_ex_filters()) {
			if (p_path.matchn(filter) || p_path.trim_prefix("res://").matchn(filter)) {
				r_encrypt = false;
				break;
			}
		}
	}

	Ref<FileAccessEncrypted> fae;
	Ref<FileAccess> ftmp = p_fd;
	if (r_encrypt) {
		Vector<uint8_t> key = p_preset->resolve_script_encryption_key();
		Vector<uint8_t> iv;
		uint64_t seed = p_preset->get_seed();
		if (seed != 0) {
			const uint8_t *ptr = p_data.ptr();
			int64_t len = p_data.size();
			for (int64_t i = 0; i < len; i++) {
				seed = ((seed << 5) + seed) ^ ptr[i];
			}

			RandomPCG rng = RandomPCG(seed);
			iv.resize(16);
			for (int i = 0; i < 16; i++) {
				iv.write[i] = rng.rand() % 256;
			}
		}

		fae.instantiate();
		ERR_FAIL_COND_V(fae.is_null(), ERR_FILE_CANT_OPEN);

		Error err = fae->open_and_parse(ftmp, key, FileAccessEncrypted::MODE_WRITE_AES256, false, iv);
		ERR_FAIL_COND_V(err != OK, ERR_FILE_CANT_OPEN);
		ftmp = fae;
	}

	// Store file content.
	ftmp->store_buffer(p_data.ptr(), p_data.size());

	if (fae.is_valid()) {
		ftmp.unref();
		fae.unref();
	}
	return OK;
}

Error EditorExportPlatform::_save_pack_file(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SaveFileInfo &p_info, const Vector<uint8_t> &p_data) {
	ERR_FAIL_COND_V_MSG(p_info.file_count < 1, ERR_PARAMETER_RANGE_ERROR, "Must select at least one file to export.");

	PackData *pd = (PackData *)p_userdata;

	const String simplified_path = simplify_path(p_info.path);
	const int progress = 2 + p_info.file_index * 100 / p_info.file_count;
	const bool large_file = p_data.size() >= 32 * 1024 * 1024;
	if (large_file && pd->ep->step(vformat(TTR("Writing %s"), simplified_path.get_file()), progress)) {
		return ERR_SKIP;
	}

	Ref<FileAccess> ftmp;
	if (pd->use_sparse_pck) {
		ftmp = FileAccess::open(pd->path.get_base_dir().path_join(simplified_path.trim_prefix("res://")), FileAccess::WRITE);
	} else {
		ftmp = pd->f;
	}

	SavedData sd;
	sd.path_utf8 = simplified_path.trim_prefix("res://").utf8();
	sd.ofs = (pd->use_sparse_pck) ? 0 : pd->f->get_position();
	sd.size = p_data.size();
	sd.delta = p_info.delta;
	sd.md5.resize(16);
	if (large_file && !p_preset->get_enc_pck()) {
		// Feed the same bytes to the pack and its checksum incrementally, so a large movie
		// can yield to the editor. Encrypted files still go through their original writer.
		ERR_FAIL_COND_V(ftmp.is_null(), ERR_FILE_CANT_OPEN);
		sd.encrypted = false;
		CryptoCore::MD5Context digest;
		RETURN_IF_ERROR(digest.start());
		constexpr int64_t chunk_size = 4 * 1024 * 1024;
		for (int64_t offset = 0; offset < p_data.size(); offset += chunk_size) {
			const int64_t size = MIN(chunk_size, p_data.size() - offset);
			const uint8_t *bytes = p_data.ptr() + offset;
			ERR_FAIL_COND_V(!ftmp->store_buffer(bytes, size), ERR_FILE_CANT_WRITE);
			RETURN_IF_ERROR(digest.update(bytes, size));
			if (pd->ep->step(vformat(TTR("Writing %d%%  %s"), (offset + size) * 100 / p_data.size(), simplified_path.get_file()), progress, false)) {
				return ERR_SKIP;
			}
		}
		RETURN_IF_ERROR(digest.finish(sd.md5.ptrw()));
	} else {
		RETURN_IF_ERROR(_encrypt_and_store_data(ftmp, p_preset, simplified_path, p_data, sd.encrypted));
		RETURN_IF_ERROR(CryptoCore::md5(p_data.ptr(), p_data.size(), sd.md5.ptrw()));
	}
	if (!pd->use_sparse_pck) {
		ERR_FAIL_COND_V(pd->f->get_position() - sd.ofs < (uint64_t)p_data.size(), ERR_FILE_CANT_WRITE);
	}

	if (!pd->use_sparse_pck) {
		int pad = _get_pad(PCK_PADDING, pd->f->get_position());
		for (int i = 0; i < pad; i++) {
			pd->f->store_8(0);
		}
	}

	pd->file_ofs.push_back(sd);

	if (pd->ep->step(vformat(TTR("File added: %s"), p_info.path), progress, large_file)) {
		return ERR_SKIP;
	}

	return OK;
}

Error EditorExportPlatform::_save_pack_patch_file(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SaveFileInfo &p_info, const Vector<uint8_t> &p_data) {
	Ref<FileAccess> old_file = PackedData::get_singleton()->try_open_path(p_info.path, p_preset->resolve_script_encryption_key());
	if (old_file.is_null()) {
		return _save_pack_file(p_preset, p_userdata, p_info, p_data);
	}

	Vector<uint8_t> old_data = old_file->get_buffer(old_file->get_length());

	// We can't rely on the MD5 as stored in the PCKs, since delta patches could have made it stale.
	if (p_data == old_data) {
		return OK; // Do nothing if the file hasn't changed.
	}

	if (!p_preset->is_patch_delta_encoding_enabled()) {
		return _save_pack_file(p_preset, p_userdata, p_info, p_data);
	}

	bool delta = false;

	for (const String &filter : p_preset->get_patch_delta_include_filter().split(",", false)) {
		String filter_stripped = filter.strip_edges();
		if (p_info.path.matchn(filter_stripped) || p_info.path.trim_prefix("res://").matchn(filter_stripped)) {
			delta = true;
			break;
		}
	}

	for (const String &filter : p_preset->get_patch_delta_exclude_filter().split(",", false)) {
		String filter_stripped = filter.strip_edges();
		if (p_info.path.matchn(filter_stripped) || p_info.path.trim_prefix("res://").matchn(filter_stripped)) {
			delta = false;
			break;
		}
	}

	Vector<uint8_t> patch_data = p_data;

	if (delta) {
		RETURN_IF_ERROR(DeltaEncoding::encode_delta(old_data, p_data, patch_data, p_preset->get_patch_delta_zstd_level()));

		int64_t reduction_bytes = MAX(0, p_data.size() - patch_data.size());
		double reduction_ratio = reduction_bytes / (double)p_data.size();

		if (reduction_ratio >= p_preset->get_patch_delta_min_reduction()) {
			print_verbose(vformat("Used delta encoding for patch of \"%s\", resulting in a patch of %d bytes, which reduced the size by %.1f%% (%d bytes) compared to the actual file.", p_info.path, patch_data.size(), reduction_ratio * 100, reduction_bytes));
		} else {
			print_verbose(vformat("Skipped delta encoding for patch of \"%s\", as it resulted in a patch of %d bytes, which only reduced the size by %.1f%% (%d bytes) compared to the actual file.", p_info.path, patch_data.size(), reduction_ratio * 100, reduction_bytes));
			patch_data = p_data;
			delta = false;
		}
	} else {
		print_verbose(vformat("Skipped delta encoding for patch of \"%s\", due to include/exclude filters.", p_info.path));
	}

	SaveFileInfo new_file_info = p_info;
	new_file_info.delta = delta;

	return _save_pack_file(p_preset, p_userdata, new_file_info, patch_data);
}

Error EditorExportPlatform::_save_zip_file(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SaveFileInfo &p_info, const Vector<uint8_t> &p_data) {
	ERR_FAIL_COND_V_MSG(p_info.file_count < 1, ERR_PARAMETER_RANGE_ERROR, "Must select at least one file to export.");

	const String path = simplify_path(p_info.path).trim_prefix("res://");

	ZipData *zd = (ZipData *)p_userdata;

	zipFile zip = (zipFile)zd->zip;
	const int progress = 2 + p_info.file_index * 100 / p_info.file_count;
	const bool large_file = p_data.size() >= 8 * 1024 * 1024;
	if (large_file && zd->ep->step(vformat(TTR("Compressing %s"), path.get_file()), progress)) {
		return ERR_SKIP;
	}

	const int opened = zipOpenNewFileInZip(zip,
			path.utf8().get_data(),
			nullptr,
			nullptr,
			0,
			nullptr,
			0,
			nullptr,
			Z_DEFLATED,
			Z_DEFAULT_COMPRESSION);

	ERR_FAIL_COND_V(opened != ZIP_OK, ERR_FILE_CANT_WRITE);
	constexpr int64_t chunk_size = 1024 * 1024;
	for (int64_t offset = 0; offset < p_data.size(); offset += chunk_size) {
		const int64_t size = MIN(chunk_size, p_data.size() - offset);
		if (zipWriteInFileInZip(zip, p_data.ptr() + offset, size) != ZIP_OK) {
			zipCloseFileInZip(zip);
			return ERR_FILE_CANT_WRITE;
		}
		if (large_file && zd->ep->step(vformat(TTR("Compressing %d%%  %s"), (offset + size) * 100 / p_data.size(), path.get_file()), progress, false)) {
			zipCloseFileInZip(zip);
			return ERR_SKIP;
		}
	}
	ERR_FAIL_COND_V(zipCloseFileInZip(zip) != ZIP_OK, ERR_FILE_CANT_WRITE);

	zd->file_count += 1;

	if (zd->ep->step(vformat(TTR("File added: %s"), p_info.path), progress, large_file)) {
		return ERR_SKIP;
	}

	return OK;
}

Error EditorExportPlatform::_save_zip_patch_file(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SaveFileInfo &p_info, const Vector<uint8_t> &p_data) {
	Ref<FileAccess> old_file = PackedData::get_singleton()->try_open_path(p_info.path);
	if (old_file.is_valid()) {
		Vector<uint8_t> old_data = old_file->get_buffer(old_file->get_length());

		// We can't rely on the MD5 as stored in the PCKs, since delta patches could have made it stale.
		if (p_data == old_data) {
			return OK; // Do nothing if the file hasn't changed.
		}
	}

	return _save_zip_file(p_preset, p_userdata, p_info, p_data);
}

Ref<Texture2D> EditorExportPlatform::get_option_icon(int p_index) const {
	Ref<Theme> theme = EditorNode::get_singleton()->get_editor_theme();
	ERR_FAIL_COND_V(theme.is_null(), Ref<Texture2D>());
	return theme->get_icon(SNAME("Play"), EditorStringName(EditorIcons));
}

String EditorExportPlatform::get_official_debugsymbols_file_name(const String &p_template_file_name) const {
	return vformat("Godot_v%s-%s_debugsymbols_%s%s", GODOT_VERSION_NUMBER, GODOT_VERSION_STATUS, p_template_file_name, ".zip");
}

String EditorExportPlatform::find_export_template(const String &p_template_file_name, String *r_err) const {
	String current_version = GODOT_VERSION_FULL_CONFIG;
	String template_path = EditorPaths::get_singleton()->get_export_templates_dir().path_join(current_version).path_join(p_template_file_name);

	if (FileAccess::exists(template_path)) {
		return template_path;
	}

	// Not found.
	if (r_err) {
		*r_err += TTR("No export template found at the expected path:") + "\n" + template_path + "\n";
	}
	return String();
}

bool EditorExportPlatform::exists_export_template(const String &p_template_file_name, String *r_err) const {
	return find_export_template(p_template_file_name, r_err) != "";
}

Ref<EditorExportPreset> EditorExportPlatform::create_preset() {
	Ref<EditorExportPreset> preset;
	preset.instantiate();
	preset->platform = Ref<EditorExportPlatform>(this);

	List<ExportOption> options;
	get_export_options(&options);

	Vector<Ref<EditorExportPlugin>> export_plugins = EditorExport::get_singleton()->get_export_plugins();
	for (int i = 0; i < export_plugins.size(); i++) {
		export_plugins.write[i]->_get_export_options(Ref<EditorExportPlatform>(this), &options);
	}

	for (const ExportOption &E : options) {
		StringName option_name = E.option.name;
		preset->properties[option_name] = E.option;
		preset->values[option_name] = E.default_value;
		preset->update_visibility[option_name] = E.update_visibility;
	}

	return preset;
}

void EditorExportPlatform::_export_find_resources(EditorFileSystemDirectory *p_dir, HashSet<String> &p_paths) {
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_export_find_resources(p_dir->get_subdir(i), p_paths);
	}

	for (int i = 0; i < p_dir->get_file_count(); i++) {
		if (p_dir->get_file_type(i) == "TextFile") {
			continue;
		}
		p_paths.insert(p_dir->get_file_path(i));
	}
}

void EditorExportPlatform::_export_find_customized_resources(const Ref<EditorExportPreset> &p_preset, EditorFileSystemDirectory *p_dir, EditorExportPreset::FileExportMode p_mode, HashSet<String> &p_paths) {
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		EditorFileSystemDirectory *subdir = p_dir->get_subdir(i);
		_export_find_customized_resources(p_preset, subdir, p_preset->get_file_export_mode(subdir->get_path(), p_mode), p_paths);
	}

	for (int i = 0; i < p_dir->get_file_count(); i++) {
		if (p_dir->get_file_type(i) == "TextFile") {
			continue;
		}
		String path = p_dir->get_file_path(i);
		EditorExportPreset::FileExportMode file_mode = p_preset->get_file_export_mode(path, p_mode);
		if (file_mode != EditorExportPreset::MODE_FILE_REMOVE) {
			p_paths.insert(path);
		}
	}
}

void EditorExportPlatform::_export_find_dependencies(const String &p_path, HashSet<String> &p_paths) {
	if (p_paths.has(p_path)) {
		return;
	}

	p_paths.insert(p_path);

	EditorFileSystemDirectory *dir;
	int file_idx;
	dir = EditorFileSystem::get_singleton()->find_file(p_path, &file_idx);
	if (!dir) {
		return;
	}

	Vector<String> deps = dir->get_file_deps(file_idx);

	for (int i = 0; i < deps.size(); i++) {
		_export_find_dependencies(deps[i], p_paths);
	}
}

void EditorExportPlatform::_edit_files_with_filter(Ref<DirAccess> &da, const Vector<String> &p_filters, HashSet<String> &r_list, bool exclude) {
	da->list_dir_begin();
	String cur_dir = da->get_current_dir().replace_char('\\', '/');
	if (!cur_dir.ends_with("/")) {
		cur_dir += "/";
	}
	String cur_dir_no_prefix = cur_dir.replace("res://", "");

	Vector<String> dirs;
	String f = da->get_next();
	while (!f.is_empty()) {
		if (da->current_is_dir()) {
			dirs.push_back(f);
		} else {
			String fullpath = cur_dir + f;
			// Test also against path without res:// so that filters like `file.txt` can work.
			String fullpath_no_prefix = cur_dir_no_prefix + f;
			for (int i = 0; i < p_filters.size(); ++i) {
				if (fullpath.matchn(p_filters[i]) || fullpath_no_prefix.matchn(p_filters[i])) {
					if (!exclude) {
						r_list.insert(fullpath);
					} else {
						r_list.erase(fullpath);
					}
				}
			}
		}
		f = da->get_next();
	}

	da->list_dir_end();

	for (int i = 0; i < dirs.size(); ++i) {
		const String &dir = dirs[i];
		if (dir.begins_with(".")) {
			continue;
		}

		if (EditorFileSystem::_should_skip_directory(cur_dir + dir)) {
			continue;
		}

		da->change_dir(dir);
		_edit_files_with_filter(da, p_filters, r_list, exclude);
		da->change_dir("..");
	}
}

void EditorExportPlatform::_edit_filter_list(HashSet<String> &r_list, const String &p_filter, bool exclude) {
	if (p_filter.is_empty()) {
		return;
	}
	Vector<String> split = p_filter.split(",");
	Vector<String> filters;
	for (int i = 0; i < split.size(); i++) {
		String f = split[i].strip_edges();
		if (f.is_empty()) {
			continue;
		}
		filters.push_back(f);
	}

	Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	ERR_FAIL_COND(da.is_null());
	_edit_files_with_filter(da, filters, r_list, exclude);
}

HashSet<String> EditorExportPlatform::get_features(const Ref<EditorExportPreset> &p_preset, bool p_debug) const {
	Ref<EditorExportPlatform> platform = p_preset->get_platform();
	List<String> feature_list;
	platform->get_platform_features(&feature_list);
	platform->get_preset_features(p_preset, &feature_list);

	HashSet<String> result;
	for (const String &E : feature_list) {
		result.insert(E);
	}

	result.insert("template");
	if (p_debug) {
		result.insert("debug");
		result.insert("template_debug");
	} else {
		result.insert("release");
		result.insert("template_release");
	}

#ifdef REAL_T_IS_DOUBLE
	result.insert("double");
#else
	result.insert("single");
#endif // REAL_T_IS_DOUBLE

	if (!p_preset->get_custom_features().is_empty()) {
		Vector<String> tmp_custom_list = p_preset->get_custom_features().split(",");

		for (int i = 0; i < tmp_custom_list.size(); i++) {
			String f = tmp_custom_list[i].strip_edges();
			if (!f.is_empty()) {
				result.insert(f);
			}
		}
	}

	return result;
}

EditorExportPlatform::ExportNotifier::ExportNotifier(EditorExportPlatform &p_platform, const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<EditorExportPlatform::DebugFlags> p_flags, bool p_enabled) {
	enabled = p_enabled;
	if (!enabled) {
		return;
	}
	HashSet<String> features = p_platform.get_features(p_preset, p_debug);
	Vector<Ref<EditorExportPlugin>> export_plugins = EditorExport::get_singleton()->get_export_plugins();
	//initial export plugin callback
	for (int i = 0; i < export_plugins.size(); i++) {
		export_plugins.write[i]->set_export_preset(p_preset);
		if (GDVIRTUAL_IS_OVERRIDDEN_PTR(export_plugins[i], _export_begin)) {
			PackedStringArray features_psa;
			for (const String &feature : features) {
				features_psa.push_back(feature);
			}
			export_plugins.write[i]->_export_begin_script(features_psa, p_debug, p_path, p_flags);
		} else {
			export_plugins.write[i]->_export_begin(features, p_debug, p_path, p_flags);
		}
	}
}

EditorExportPlatform::ExportNotifier::~ExportNotifier() {
	if (!enabled) {
		return;
	}
	Vector<Ref<EditorExportPlugin>> export_plugins = EditorExport::get_singleton()->get_export_plugins();
	for (int i = 0; i < export_plugins.size(); i++) {
		if (GDVIRTUAL_IS_OVERRIDDEN_PTR(export_plugins[i], _export_end)) {
			export_plugins.write[i]->_export_end_script();
		} else {
			export_plugins.write[i]->_export_end();
		}
		export_plugins.write[i]->_export_end_clear();
		export_plugins.write[i]->set_export_preset(Ref<EditorExportPreset>());
	}
}

bool EditorExportPlatform::_export_customize_dictionary(Dictionary &dict, LocalVector<Ref<EditorExportPlugin>> &customize_resources_plugins) {
	bool changed = false;

	for (const Variant &K : dict.get_key_list()) {
		Variant v = dict[K];
		switch (v.get_type()) {
			case Variant::OBJECT: {
				Ref<Resource> res = v;
				if (res.is_valid()) {
					for (Ref<EditorExportPlugin> &plugin : customize_resources_plugins) {
						Ref<Resource> new_res = plugin->_customize_resource(res, "");
						if (new_res.is_valid()) {
							changed = true;
							if (new_res != res) {
								dict[K] = new_res;
								res = new_res;
							}
							break;
						}
					}

					// If it was not replaced, go through and see if there is something to replace.
					if (res.is_valid() && !res->get_path().is_resource_file() && _export_customize_object(res.ptr(), customize_resources_plugins)) {
						changed = true;
					}
				}

			} break;
			case Variant::DICTIONARY: {
				Dictionary d = v;
				if (_export_customize_dictionary(d, customize_resources_plugins)) {
					changed = true;
				}
			} break;
			case Variant::ARRAY: {
				Array a = v;
				if (_export_customize_array(a, customize_resources_plugins)) {
					changed = true;
				}
			} break;
			default: {
			}
		}
	}
	return changed;
}

bool EditorExportPlatform::_export_customize_array(Array &arr, LocalVector<Ref<EditorExportPlugin>> &customize_resources_plugins) {
	bool changed = false;

	for (int i = 0; i < arr.size(); i++) {
		Variant v = arr.get(i);
		switch (v.get_type()) {
			case Variant::OBJECT: {
				Ref<Resource> res = v;
				if (res.is_valid()) {
					for (Ref<EditorExportPlugin> &plugin : customize_resources_plugins) {
						Ref<Resource> new_res = plugin->_customize_resource(res, "");
						if (new_res.is_valid()) {
							changed = true;
							if (new_res != res) {
								arr.set(i, new_res);
								res = new_res;
							}
							break;
						}
					}

					// If it was not replaced, go through and see if there is something to replace.
					if (res.is_valid() && !res->get_path().is_resource_file() && _export_customize_object(res.ptr(), customize_resources_plugins)) {
						changed = true;
					}
				}
			} break;
			case Variant::DICTIONARY: {
				Dictionary d = v;
				if (_export_customize_dictionary(d, customize_resources_plugins)) {
					changed = true;
				}
			} break;
			case Variant::ARRAY: {
				Array a = v;
				if (_export_customize_array(a, customize_resources_plugins)) {
					changed = true;
				}
			} break;
			default: {
			}
		}
	}
	return changed;
}

bool EditorExportPlatform::_export_customize_object(Object *p_object, LocalVector<Ref<EditorExportPlugin>> &customize_resources_plugins) {
	bool changed = false;

	List<PropertyInfo> props;
	p_object->get_property_list(&props);
	for (const PropertyInfo &E : props) {
		// Only stored properties end up in the exported file. The others include properties that
		// _validate_property() disabled, whose getters may error (e.g. GPUParticles3D's unused draw passes).
		if (!(E.usage & PROPERTY_USAGE_STORAGE)) {
			continue;
		}

		switch (E.type) {
			case Variant::OBJECT: {
				Ref<Resource> res = p_object->get(E.name);
				if (res.is_valid()) {
					for (Ref<EditorExportPlugin> &plugin : customize_resources_plugins) {
						Ref<Resource> new_res = plugin->_customize_resource(res, "");
						if (new_res.is_valid()) {
							changed = true;
							if (new_res != res) {
								p_object->set(E.name, new_res);
								res = new_res;
							}
							break;
						}
					}

					// If it was not replaced, go through and see if there is something to replace.
					if (res.is_valid() && !res->get_path().is_resource_file() && _export_customize_object(res.ptr(), customize_resources_plugins)) {
						changed = true;
					}
				}

			} break;
			case Variant::DICTIONARY: {
				Dictionary d = p_object->get(E.name);
				if (_export_customize_dictionary(d, customize_resources_plugins)) {
					if (p_object->get(E.name) != d) {
						p_object->set(E.name, d);
					}

					changed = true;
				}
			} break;
			case Variant::ARRAY: {
				Array a = p_object->get(E.name);
				if (_export_customize_array(a, customize_resources_plugins)) {
					if (p_object->get(E.name) != a) {
						p_object->set(E.name, a);
					}

					changed = true;
				}
			} break;
			default: {
			}
		}
	}
	return changed;
}

bool EditorExportPlatform::_is_editable_ancestor(Node *p_root, Node *p_node) {
	while (p_node != nullptr && p_node != p_root) {
		if (p_root->is_editable_instance(p_node)) {
			return true;
		}
		p_node = p_node->get_owner();
	}
	return false;
}

bool EditorExportPlatform::_export_customize_scene_resources(Node *p_root, Node *p_node, LocalVector<Ref<EditorExportPlugin>> &customize_resources_plugins) {
	bool changed = false;

	if (p_root == p_node || p_node->get_owner() == p_root || _is_editable_ancestor(p_root, p_node)) {
		if (_export_customize_object(p_node, customize_resources_plugins)) {
			changed = true;
		}
	}

	for (int i = 0; i < p_node->get_child_count(); i++) {
		if (_export_customize_scene_resources(p_root, p_node->get_child(i), customize_resources_plugins)) {
			changed = true;
		}
	}

	return changed;
}

#ifdef RD_ENABLED
#ifndef _3D_DISABLED
static void _collect_native_passes(Ref<Material> p_material, uint64_t p_format, RSE::PrimitiveType p_primitive, bool p_opaque_only, bool p_fades, HashSet<Array> &r_layouts) {
	for (; SceneState::is_pipeline_material(p_material.ptr()); p_material = p_material->get_next_pass()) {
		const BaseMaterial3D *base = Object::cast_to<BaseMaterial3D>(p_material.ptr());
		if (!base || (p_opaque_only && base->get_transparency() != BaseMaterial3D::TRANSPARENCY_DISABLED)) {
			continue;
		}
		const PackedByteArray description = base->get_pipeline_shader_description();
		if (!description.is_empty()) {
			r_layouts.insert(Array{ description, int64_t(p_format), int64_t(p_primitive), p_fades });
		}
	}
}

static void _collect_component_layouts(const GeometryInstance3D *p_instance, HashSet<Array> &r_layouts) {
	const bool fades = p_instance->can_fade();
	if (Object::cast_to<SpriteBase3D>(p_instance) || Object::cast_to<Label3D>(p_instance)) {
		constexpr uint64_t format = SpritePipeline::FORMAT;
		const Ref<Material> replacement = p_instance->get_material_override();
		if (replacement.is_valid()) {
			_collect_native_passes(replacement, format, RSE::PRIMITIVE_TRIANGLES, false, fades, r_layouts);
		} else {
			const SpritePipeline::Materials materials = SpritePipeline::from_node(p_instance);
			_collect_native_passes(materials.first, format, RSE::PRIMITIVE_TRIANGLES, false, fades, r_layouts);
			_collect_native_passes(materials.second, format, RSE::PRIMITIVE_TRIANGLES, false, fades, r_layouts);
		}
		_collect_native_passes(p_instance->get_material_overlay(), format, RSE::PRIMITIVE_TRIANGLES, false, fades, r_layouts);
		return;
	}

	const MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(p_instance);
	const MultiMeshInstance3D *multi = Object::cast_to<MultiMeshInstance3D>(p_instance);
	if (!instance && !multi) {
		return;
	}

	// A MultiMesh uses the original vertex buffers. PipelineSurface::instanced
	// selects the deformed vertex layout and stays false for these static meshes.
	RenderingServerTypes::PipelineSurface primitive;
	const Variant resource = instance ? Variant(instance->get_mesh()) : Variant(multi->get_multimesh());
	const Ref<Mesh> mesh = SceneState::get_pipeline_mesh(resource, primitive);
	if (mesh.is_null() || (!primitive.format && mesh->get_blend_shape_count())) {
		return;
	}
	const ArrayMesh *array_mesh = multi ? Object::cast_to<ArrayMesh>(mesh.ptr()) : nullptr;
	const Ref<ArrayMesh> shadow = array_mesh ? array_mesh->get_shadow_mesh() : Ref<ArrayMesh>();
	const int count = primitive.format ? 1 : mesh->get_surface_count();
	for (int i = 0; i < count; i++) {
		const uint64_t format = primitive.format ? primitive.format : uint64_t(mesh->surface_get_format(i));
		if (format & RSE::ARRAY_FORMAT_BONES) {
			continue;
		}
		const RSE::PrimitiveType type = primitive.format ? primitive.primitive : RSE::PrimitiveType(mesh->surface_get_primitive_type(i));
		// The compact native inventory has only one layout. Leave MultiMesh
		// surfaces with a different shadow layout to the ordinary load path.
		if (shadow.is_valid() && (i >= shadow->get_surface_count() || uint64_t(shadow->surface_get_format(i)) != format || RSE::PrimitiveType(shadow->surface_get_primitive_type(i)) != type)) {
			continue;
		}

		Ref<Material> active = p_instance->get_material_override();
		if (active.is_null() && instance && i < instance->get_surface_override_material_count()) {
			active = instance->get_surface_override_material(i);
		}
		if (active.is_null()) {
			active = mesh->surface_get_material(i);
		}
		_collect_native_passes(active, format, type, true, fades, r_layouts);
		_collect_native_passes(p_instance->get_material_overlay(), format, type, true, fades, r_layouts);
	}
}
#endif

static void _collect_scene_programs(Node *p_node, PackedStringArray &r_programs, HashSet<Array> &r_layouts) {
	Ref<Material> material;
	if (GPUParticles2D *particles = Object::cast_to<GPUParticles2D>(p_node)) {
		material = particles->get_process_material();
	}
#ifndef _3D_DISABLED
	if (GPUParticles3D *particles = Object::cast_to<GPUParticles3D>(p_node)) {
		material = particles->get_process_material();
	}
	if (const GeometryInstance3D *instance = Object::cast_to<GeometryInstance3D>(p_node)) {
		_collect_component_layouts(instance, r_layouts);
	}
#endif
	if (material.is_valid()) {
		RendererRD::MaterialStorage::ShaderDataUsers users;
		RendererRD::MaterialStorage::ShaderData *data = users.add(material->get_rid(), RendererRD::MaterialStorage::SHADER_TYPE_PARTICLES);
		if (data) {
			const Pair<ShaderRD *, RID> version = data->get_native_shader_and_version();
			if (version.first && version.second.is_valid()) {
				// Only the version ID is portable. The renderer supplies its own API
				// and group directory. Never include source or GPU binaries here.
				const String key = version.first->version_get_cache_file_relative_path(version.second, 0, "").get_file().get_slice(".", 0);
				if (!key.is_empty() && !r_programs.has(key)) {
					r_programs.push_back(key);
				}
			}
		}
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_collect_scene_programs(p_node->get_child(i), r_programs, r_layouts);
	}
}
#endif

// The final scene can inherit both its mesh and its materials from other
// resources. Use the editor's resolved dependency graph, once per export.
// The importer already records source and output checksums for large assets.
struct EditorExportPlatform::SceneProgramDependencies {
	HashMap<String, String> hashes;

	String get_hash(const String &p_path) {
		if (const String *known = hashes.getptr(p_path)) {
			return *known;
		}
		// Missing or circular dependencies make the scene ineligible for reuse.
		hashes.insert(p_path, String());
		int index;
		EditorFileSystemDirectory *dir = EditorFileSystem::get_singleton()->find_file(p_path, &index);
		if (!dir) {
			return String();
		}

		StringBuilder input;
		input.append(p_path);
		if (FileAccess::exists(p_path + ".import")) {
			const String metadata = FileAccess::get_md5(p_path + ".import");
			const String checksum = ResourceFormatImporter::get_singleton()->get_import_base_path(p_path) + ".md5";
			const String imported = FileAccess::get_md5(FileAccess::exists(checksum) ? checksum : p_path);
			if (metadata.is_empty() || imported.is_empty()) {
				return String();
			}
			input.append(metadata);
			input.append(imported);
		} else {
			const String source = FileAccess::get_md5(p_path);
			if (source.is_empty()) {
				return String();
			}
			input.append(source);
		}
		for (const String &dependency : dir->get_file_deps(index)) {
			const String hash = get_hash(dependency);
			if (hash.is_empty()) {
				return String();
			}
			input.append(hash);
		}
		const String hash = input.as_string().md5_text();
		hashes[p_path] = hash;
		return hash;
	}
};

String EditorExportPlatform::_export_customize(const String &p_path, LocalVector<Ref<EditorExportPlugin>> &customize_resources_plugins, LocalVector<Ref<EditorExportPlugin>> &customize_scenes_plugins, HashMap<String, FileExportCache> &export_cache, const String &export_base_path, bool p_force_save, SceneProgramDependencies *p_program_dependencies) {
	if (!p_force_save && customize_resources_plugins.is_empty() && customize_scenes_plugins.is_empty()) {
		return p_path; // do none
	}

	const String scene_program_hash = p_program_dependencies ? p_program_dependencies->get_hash(p_path) : String();
	if (export_cache.has(p_path)) {
		FileExportCache &fec = export_cache[p_path];

		const bool programs_match = !p_program_dependencies || (!scene_program_hash.is_empty() && fec.scene_program_hash == scene_program_hash);
		if (programs_match && (fec.saved_path.is_empty() || FileAccess::exists(fec.saved_path))) {
			// Destination file exists (was not erased) or not needed

			uint64_t mod_time = FileAccess::get_modified_time(p_path);
			if (fec.source_modified_time == mod_time) {
				// Cached (modified time matches).
				fec.used = true;
				return fec.saved_path.is_empty() ? p_path : fec.saved_path;
			}

			String md5 = FileAccess::get_md5(p_path);
			if (FileAccess::exists(p_path + ".import")) {
				// Also consider the import file in the string
				md5 += FileAccess::get_md5(p_path + ".import");
			}
			if (fec.source_md5 == md5) {
				// Cached (md5 matches).
				fec.source_modified_time = mod_time;
				fec.used = true;
				return fec.saved_path.is_empty() ? p_path : fec.saved_path;
			}
		}
	}

	FileExportCache fec;
	fec.used = true;
	fec.source_modified_time = FileAccess::get_modified_time(p_path);

	String md5 = FileAccess::get_md5(p_path);
	if (FileAccess::exists(p_path + ".import")) {
		// Also consider the import file in the string
		md5 += FileAccess::get_md5(p_path + ".import");
	}

	fec.source_md5 = md5;
	fec.scene_program_hash = scene_program_hash;

	// Check if it should convert

	String type = ResourceLoader::get_resource_type(p_path);

	bool modified = false;

	String save_path;

	if (type == "PackedScene") { // Its a scene.
		Ref<PackedScene> ps = ResourceLoader::load(p_path, "PackedScene", ResourceFormatLoader::CACHE_MODE_IGNORE);
		ERR_FAIL_COND_V(ps.is_null(), p_path);
		Node *node = ps->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE); // Make sure the child scene root gets the correct inheritance chain.
		ERR_FAIL_NULL_V(node, p_path);
		if (!customize_scenes_plugins.is_empty()) {
			for (Ref<EditorExportPlugin> &plugin : customize_scenes_plugins) {
				Node *customized = plugin->_customize_scene(node, p_path);
				if (customized != nullptr) {
					node = customized;
					modified = true;
				}
			}
		}
		if (!customize_resources_plugins.is_empty()) {
			if (_export_customize_scene_resources(node, node, customize_resources_plugins)) {
				modified = true;
			}
		}

#ifdef RD_ENABLED
		if (p_program_dependencies) {
			HashSet<Array> layouts;
			_collect_scene_programs(node, fec.particle_programs, layouts);
			for (const Array &layout : layouts) {
				fec.native_layouts.push_back(layout);
			}
		}
#endif
		Ref<PackedScene> export_scene;
		PackedInt32Array pipeline_surfaces;
		if (modified || p_force_save) {
			// Repacking for customization or text conversion can change the variant indices.
			export_scene.instantiate();
			export_scene->pack(node);
			pipeline_surfaces = export_scene->get_state()->get_pipeline_surfaces();
		} else if (p_path.has_extension("scn")) {
			// Keep the original binary scene's state and attach the inventory only to an export copy.
			pipeline_surfaces = ps->get_state()->get_pipeline_surfaces();
			if (!pipeline_surfaces.is_empty()) {
				export_scene = ps->duplicate();
			}
		}

		if (export_scene.is_valid()) {
			export_scene->set_pipeline_surfaces(pipeline_surfaces);
			String base_file = p_path.get_file().get_basename() + ".scn";
			save_path = export_base_path.path_join("export-" + p_path.md5_text() + "-" + base_file);

			Error err = ResourceSaver::save(export_scene, save_path);
			ERR_FAIL_COND_V_MSG(err != OK, p_path, "Unable to save export scene file to: " + save_path);
		}

		node->queue_free();
	} else {
		Ref<Resource> res = ResourceLoader::load(p_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
		ERR_FAIL_COND_V(res.is_null(), p_path);

		if (!customize_resources_plugins.is_empty()) {
			for (Ref<EditorExportPlugin> &plugin : customize_resources_plugins) {
				Ref<Resource> new_res = plugin->_customize_resource(res, p_path);
				if (new_res.is_valid()) {
					modified = true;
					if (new_res != res) {
						res = new_res;
					}
					break;
				}
			}

			if (_export_customize_object(res.ptr(), customize_resources_plugins)) {
				modified = true;
			}
		}

		if (modified || p_force_save) {
			// If modified, save it again. This is also used for TRES -> RES conversion on export.

			String base_file = p_path.get_file().get_basename() + ".res"; // use RES for saving (binary)
			save_path = export_base_path.path_join("export-" + p_path.md5_text() + "-" + base_file);

			Error err = ResourceSaver::save(res, save_path);
			ERR_FAIL_COND_V_MSG(err != OK, p_path, "Unable to save export resource file to: " + save_path);
		}
	}

	fec.saved_path = save_path;

	export_cache[p_path] = fec;

	return save_path.is_empty() ? p_path : save_path;
}

Dictionary EditorExportPlatform::get_internal_export_files(const Ref<EditorExportPreset> &p_preset, bool p_debug) {
	Dictionary files;

	// Text server support data.
	if (TS->has_feature(TextServer::FEATURE_USE_SUPPORT_DATA)) {
		bool include_data = (bool)get_project_setting(p_preset, "internationalization/locale/include_text_server_data");
		if (!include_data) {
			Vector<String> translations = get_project_setting(p_preset, "internationalization/locale/translations");
			for (const String &t : translations) {
				Ref<Translation> tr = ResourceLoader::load(t);
				if (tr.is_valid() && TS->is_locale_using_support_data(tr->get_locale())) {
					include_data = true;
					break;
				}
			}
			if (TS->is_locale_using_support_data(get_project_setting(p_preset, "internationalization/locale/fallback"))) {
				include_data = true;
			}
		}
		if (include_data) {
			String ts_name = TS->get_support_data_filename();
			String ts_target = "res://" + ts_name;
			if (!ts_name.is_empty()) {
				bool export_ok = false;
				if (FileAccess::exists(ts_target)) { // Include user supplied data file.
					const PackedByteArray &ts_data = FileAccess::get_file_as_bytes(ts_target);
					if (!ts_data.is_empty()) {
						add_message(EXPORT_MESSAGE_INFO, TTR("Export"), TTR("Using user provided text server data, text display in the exported project might be broken if export template was built with different ICU version!"));
						files[ts_target] = ts_data;
						export_ok = true;
					}
				} else {
					String current_version = GODOT_VERSION_FULL_CONFIG;
					String template_path = EditorPaths::get_singleton()->get_export_templates_dir().path_join(current_version);
					if (p_debug && p_preset->has("custom_template/debug") && p_preset->get("custom_template/debug") != "") {
						template_path = p_preset->get("custom_template/debug").operator String().get_base_dir();
					} else if (!p_debug && p_preset->has("custom_template/release") && p_preset->get("custom_template/release") != "") {
						template_path = p_preset->get("custom_template/release").operator String().get_base_dir();
					}
					String data_file_name = template_path.path_join(ts_name);
					if (FileAccess::exists(data_file_name)) {
						const PackedByteArray &ts_data = FileAccess::get_file_as_bytes(data_file_name);
						if (!ts_data.is_empty()) {
							print_line("Using text server data from export templates.");
							files[ts_target] = ts_data;
							export_ok = true;
						}
					} else {
						const PackedByteArray &ts_data = TS->get_support_data();
						if (!ts_data.is_empty()) {
							add_message(EXPORT_MESSAGE_INFO, TTR("Export"), TTR("Using editor embedded text server data, text display in the exported project might be broken if export template was built with different ICU version!"));
							files[ts_target] = ts_data;
							export_ok = true;
						}
					}
				}
				if (!export_ok) {
					add_message(EXPORT_MESSAGE_WARNING, TTR("Export"), TTR("Missing text server data, text display in the exported project might be broken!"));
				}
			}
		}
	}

	return files;
}

Vector<String> EditorExportPlatform::get_forced_export_files(const Ref<EditorExportPreset> &p_preset) {
	Vector<String> files;

	files.push_back(ProjectSettings::get_singleton()->get_global_class_list_path());

	String icon = ResourceUID::ensure_path(get_project_setting(p_preset, "application/config/icon"));
	String splash = ResourceUID::ensure_path(get_project_setting(p_preset, "application/boot_splash/image"));
	if (!icon.is_empty() && FileAccess::exists(icon)) {
		files.push_back(icon);
	}
	if (!splash.is_empty() && FileAccess::exists(splash) && icon != splash) {
		files.push_back(splash);
	}

	String extension_list_config_file = GDExtension::get_extension_list_config_file();
	if (FileAccess::exists(extension_list_config_file)) {
		files.push_back(extension_list_config_file);
	}

	return files;
}

Error EditorExportPlatform::_script_save_file(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SaveFileInfo &p_info, const Vector<uint8_t> &p_data) {
	Callable cb = ((ScriptCallbackData *)p_userdata)->file_cb;
	ERR_FAIL_COND_V(!cb.is_valid(), FAILED);

	Variant ret;

#ifndef DISABLE_DEPRECATED
	if (cb.get_argument_count() == 7) {
		Variant v_path = simplify_path(p_info.path);
		Variant v_data = p_data;
		Variant v_file_index = p_info.file_index;
		Variant v_file_count = p_info.file_count;
		Variant v_enc_in_filter = PackedStringArray();
		Variant v_enc_ex_filter = PackedStringArray();
		Variant v_enc_key = PackedByteArray();

		if (p_preset->get_enc_pck()) {
			v_enc_in_filter = p_preset->get_enc_in_filters();
			v_enc_ex_filter = p_preset->get_enc_ex_filters();
			v_enc_key = p_preset->resolve_script_encryption_key();
		}

		Callable::CallError ce;
		const Variant *args[7] = { &v_path, &v_data, &v_file_index, &v_file_count, &v_enc_in_filter, &v_enc_ex_filter, &v_enc_key };
		cb.callp(args, 7, ret, ce);
		ERR_FAIL_COND_V_MSG(ce.error != Callable::CallError::CALL_OK, FAILED, vformat("Failed to execute file save callback: %s.", Variant::get_callable_error_text(cb, args, 7, ce)));
	} else
#endif
	{
		Dictionary info;
		info["path"] = simplify_path(p_info.path);
		info["source_path"] = simplify_path(p_info.source_path);
		info["file_index"] = p_info.file_index;
		info["file_count"] = p_info.file_count;

		Variant v_info = info;
		Variant v_data = p_data;

		Callable::CallError ce;
		const Variant *args[2] = { &v_info, &v_data };
		cb.callp(args, 2, ret, ce);
		ERR_FAIL_COND_V_MSG(ce.error != Callable::CallError::CALL_OK, FAILED, vformat("Failed to execute file save callback: %s.", Variant::get_callable_error_text(cb, args, 2, ce)));
	}

	return (Error)ret.operator int();
}

Error EditorExportPlatform::_script_add_shared_object(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SharedObject &p_so) {
	Callable cb = ((ScriptCallbackData *)p_userdata)->so_cb;
	if (!cb.is_valid()) {
		return OK; // Optional.
	}

	Variant path = p_so.path;
	Variant tags = p_so.tags;
	Variant target = p_so.target;

	Variant ret;
	Callable::CallError ce;
	const Variant *args[3] = { &path, &tags, &target };

	cb.callp(args, 3, ret, ce);
	ERR_FAIL_COND_V_MSG(ce.error != Callable::CallError::CALL_OK, FAILED, vformat("Failed to execute shared object save callback: %s.", Variant::get_callable_error_text(cb, args, 3, ce)));

	return (Error)ret.operator int();
}

Error EditorExportPlatform::_export_project_files(const Ref<EditorExportPreset> &p_preset, bool p_debug, const Callable &p_save_func, const Callable &p_so_func) {
	ScriptCallbackData data;
	data.file_cb = p_save_func;
	data.so_cb = p_so_func;
	return export_project_files(p_preset, p_debug, _script_save_file, nullptr, &data, _script_add_shared_object);
}

Error EditorExportPlatform::export_project_files(const Ref<EditorExportPreset> &p_preset, bool p_debug, SaveFileFunction p_save_func, RemoveFileFunction p_remove_func, void *p_udata, SaveSharedObjectFunction p_so_func) {
	//figure out paths of files that will be exported
	HashSet<String> paths;
	Vector<String> path_remaps;

	if (p_preset->get_export_filter() == EditorExportPreset::EXPORT_ALL_RESOURCES) {
		//find stuff
		_export_find_resources(EditorFileSystem::get_singleton()->get_filesystem(), paths);
	} else if (p_preset->get_export_filter() == EditorExportPreset::EXCLUDE_SELECTED_RESOURCES) {
		_export_find_resources(EditorFileSystem::get_singleton()->get_filesystem(), paths);
		Vector<String> files = p_preset->get_files_to_export();
		for (int i = 0; i < files.size(); i++) {
			paths.erase(files[i]);
		}
	} else if (p_preset->get_export_filter() == EditorExportPreset::EXPORT_CUSTOMIZED) {
		_export_find_customized_resources(p_preset, EditorFileSystem::get_singleton()->get_filesystem(), p_preset->get_file_export_mode("res://"), paths);
	} else {
		bool scenes_only = p_preset->get_export_filter() == EditorExportPreset::EXPORT_SELECTED_SCENES;

		Vector<String> files = p_preset->get_files_to_export();
		for (int i = 0; i < files.size(); i++) {
			if (scenes_only && ResourceLoader::get_resource_type(files[i]) != "PackedScene") {
				continue;
			}

			_export_find_dependencies(files[i], paths);
		}

		// Add autoload resources and their dependencies
		List<PropertyInfo> props;
		ProjectSettings::get_singleton()->get_property_list(&props);

		for (const PropertyInfo &pi : props) {
			if (!pi.name.begins_with("autoload/")) {
				continue;
			}

			String autoload_path = get_project_setting(p_preset, pi.name);

			if (autoload_path.begins_with("*")) {
				autoload_path = autoload_path.substr(1);
			}

			_export_find_dependencies(ResourceUID::ensure_path(autoload_path), paths);
		}
	}

	//add native icons to non-resource include list
	_edit_filter_list(paths, String("*.icns"), false);
	_edit_filter_list(paths, String("*.ico"), false);

	_edit_filter_list(paths, p_preset->get_include_filter(), false);
	_edit_filter_list(paths, p_preset->get_exclude_filter(), true);

	// Ignore import files, since these are automatically added to the jar later with the resources
	_edit_filter_list(paths, String("*.import"), true);

	EditorExportSaveProxy save_proxy(p_save_func, p_remove_func != nullptr);

	Error err = OK;
	Vector<Ref<EditorExportPlugin>> export_plugins = EditorExport::get_singleton()->get_export_plugins();

	struct SortByName {
		bool operator()(const Ref<EditorExportPlugin> &left, const Ref<EditorExportPlugin> &right) const {
			return left->get_name() < right->get_name();
		}
	};

	auto add_shared_objects_and_extra_files_from_export_plugins = [&](int p_file_index) {
		for (int i = 0; i < export_plugins.size(); i++) {
			if (p_so_func) {
				for (int j = 0; j < export_plugins[i]->shared_objects.size(); j++) {
					err = p_so_func(p_preset, p_udata, export_plugins[i]->shared_objects[j]);
					if (err != OK) {
						return err;
					}
				}
			}
			for (int j = 0; j < export_plugins[i]->extra_files.size(); j++) {
				EditorExportPlatform::SaveFileInfo save_info;
				save_info.path = export_plugins[i]->extra_files[j].path;
				save_info.source_path = save_info.path;
				save_info.file_index = p_file_index;
				save_info.file_count = paths.size();
				err = save_proxy.save_file(p_preset, p_udata, save_info, export_plugins[i]->extra_files[j].data);
				if (err != OK) {
					return err;
				}
			}

			export_plugins.write[i]->_clear();
		}

		return OK;
	};

	// Always sort by name, to so if for some reason they are re-arranged, it still works.
	export_plugins.sort_custom<SortByName>();

	HashSet<String> features = get_features(p_preset, p_debug);
	PackedStringArray features_psa;
	for (const String &feature : features) {
		features_psa.push_back(feature);
	}

	// Check if custom processing is needed
	uint32_t custom_resources_hash = HASH_MURMUR3_SEED;
	uint32_t custom_scene_hash = HASH_MURMUR3_SEED;

	LocalVector<Ref<EditorExportPlugin>> customize_resources_plugins;
	LocalVector<Ref<EditorExportPlugin>> customize_scenes_plugins;

	for (int i = 0; i < export_plugins.size(); i++) {
		if (export_plugins.write[i]->_begin_customize_resources(Ref<EditorExportPlatform>(this), features_psa)) {
			customize_resources_plugins.push_back(export_plugins[i]);

			custom_resources_hash = hash_murmur3_one_64(export_plugins[i]->get_name().hash64(), custom_resources_hash);
			uint64_t hash = export_plugins[i]->_get_customization_configuration_hash();
			custom_resources_hash = hash_murmur3_one_64(hash, custom_resources_hash);
		}
		if (export_plugins.write[i]->_begin_customize_scenes(Ref<EditorExportPlatform>(this), features_psa)) {
			customize_scenes_plugins.push_back(export_plugins[i]);

			custom_resources_hash = hash_murmur3_one_64(export_plugins[i]->get_name().hash64(), custom_resources_hash);
			uint64_t hash = export_plugins[i]->_get_customization_configuration_hash();
			custom_scene_hash = hash_murmur3_one_64(hash, custom_scene_hash);
		}
	}

	// Every return before the end of the customization below (the user canceling while packing makes save_file()
	// return ERR_SKIP; any error) skips _end_customize_*(): the plugins that began customizing are told the export
	// stopped, or work they started in the background runs on (the shader baker's compilations kept every core busy
	// after a cancelled export, and the editor could not quit until they ended).
	struct CustomizationAbortNotifier {
		LocalVector<Ref<EditorExportPlugin>> &resources_plugins;
		LocalVector<Ref<EditorExportPlugin>> &scenes_plugins;
		bool ended = false;

		CustomizationAbortNotifier(LocalVector<Ref<EditorExportPlugin>> &p_resources_plugins, LocalVector<Ref<EditorExportPlugin>> &p_scenes_plugins) :
				resources_plugins(p_resources_plugins), scenes_plugins(p_scenes_plugins) {}

		~CustomizationAbortNotifier() {
			if (ended) {
				return;
			}
			for (Ref<EditorExportPlugin> &plugin : resources_plugins) {
				plugin->_abort_customize_resources();
			}
			for (Ref<EditorExportPlugin> &plugin : scenes_plugins) {
				plugin->_abort_customize_scenes();
			}
		}
	} customization_abort_notifier(customize_resources_plugins, customize_scenes_plugins);

	// Add any files that might've been defined during the initial steps of the export plugins.
	err = add_shared_objects_and_extra_files_from_export_plugins(0);
	if (err != OK) {
		return err;
	}

	// A cache hit skips scene packing, including generation of the pipeline inventory.
	static constexpr uint32_t SCENE_PIPELINE_SURFACES_VERSION = 8;
	bool collect_programs = false;
#ifdef RD_ENABLED
	collect_programs = bool(p_preset->get("shader_baker/enabled")) && RendererRD::MaterialStorage::get_singleton();
#endif
	// Never reuse a headless entry as a valid empty inventory.
	custom_resources_hash = hash_murmur3_one_32(collect_programs, custom_resources_hash);
	SceneProgramDependencies program_dependencies;
	const bool convert_text_to_binary = get_project_setting(p_preset, "editor/export/convert_text_resources_to_binary");
	custom_resources_hash = hash_murmur3_one_32(SCENE_PIPELINE_SURFACES_VERSION, custom_resources_hash);
	custom_resources_hash = hash_murmur3_one_32(convert_text_to_binary, custom_resources_hash);

	HashMap<String, FileExportCache> export_cache;
	String export_base_path = ProjectSettings::get_singleton()->get_project_data_path().path_join("exported/") + itos(custom_resources_hash);

	if (convert_text_to_binary || !customize_resources_plugins.is_empty() || !customize_scenes_plugins.is_empty()) {
		// See if we have something to open
		Ref<FileAccess> f = FileAccess::open(export_base_path.path_join("file_cache"), FileAccess::READ);
		if (f.is_valid()) {
			String l = f->get_line();
			while (l != String()) {
				Vector<String> fields = l.split("::");
				if (fields.size() == 7) {
					FileExportCache fec;
					const String &path = fields[0];
					fec.source_md5 = fields[1].strip_edges();
					fec.source_modified_time = fields[2].strip_edges().to_int();
					fec.saved_path = fields[3];
					fec.scene_program_hash = fields[6];
					fec.particle_programs = fields[4].strip_edges().split(",", false);
					if (!fields[5].is_empty()) {
						const Variant layouts = CoreBind::Marshalls::get_singleton()->base64_to_variant(fields[5]);
						if (layouts.get_type() == Variant::ARRAY) {
							fec.native_layouts = layouts;
						}
					}
					fec.used = false; // Assume unused until used.
					export_cache[path] = fec;
				}
				l = f->get_line();
			}
		} else {
			// create the path
			Ref<DirAccess> d = DirAccess::create(DirAccess::ACCESS_RESOURCES);
			d->change_dir(ProjectSettings::get_singleton()->get_project_data_path());
			d->make_dir_recursive("exported/" + itos(custom_resources_hash));
		}
	}

	for (int i = 0; i < export_plugins.size(); i++) {
		export_plugins.write[i]->set_export_base_path(export_base_path);
	}

	EditorExportPlatform::SaveFileInfo save_info;
	save_info.file_count = paths.size();
#if defined(RD_ENABLED) && !defined(_3D_DISABLED)
	// The preload list is an intersection with the actual export. It never
	// adds scenes or their dependencies to a preset that excludes them.
	Dictionary pipeline_groups = Dictionary(get_project_setting(p_preset, "rendering/pipeline_compilation/scene_groups")).duplicate();
	const bool pipeline_all_scenes = get_project_setting(p_preset, "rendering/pipeline_compilation/all_scenes_group");
	const bool collect_exported_scenes = pipeline_all_scenes || !pipeline_groups.is_empty();
	HashMap<String, String> exported_scenes;
#endif
	// We initialize index to -1 to allow us to increment the index at the beginning of the loop instead.
	save_info.file_index = save_info.file_count > 0 ? -1 : 0;

	for (const String &path : paths) {
		save_info.source_path = path;
		save_info.file_index++;

		String type = ResourceLoader::get_resource_type(path);

		bool has_import_file = FileAccess::exists(path + ".import");
		Ref<ConfigFile> config;
		if (has_import_file) {
			config.instantiate();
			err = config->load(path + ".import");
			if (err != OK) {
				ERR_PRINT("Could not parse: '" + path + "', not exported.");
				continue;
			}

			String importer_type = config->get_value("remap", "importer");

			if (importer_type == "skip") {
				// Skip file.
				continue;
			}
		}

		bool do_export = true;
		for (int i = 0; i < export_plugins.size(); i++) {
			if (GDVIRTUAL_IS_OVERRIDDEN_PTR(export_plugins[i], _export_file)) {
				export_plugins.write[i]->_export_file_script(path, type, features_psa);
			} else {
				export_plugins.write[i]->_export_file(path, type, features);
			}
			if (p_so_func) {
				for (int j = 0; j < export_plugins[i]->shared_objects.size(); j++) {
					err = p_so_func(p_preset, p_udata, export_plugins[i]->shared_objects[j]);
					if (err != OK) {
						return err;
					}
				}
			}

			for (const EditorExportPlugin::ExtraFile &extra_file : export_plugins[i]->extra_files) {
				save_info.path = extra_file.path;
				save_info.source_path = extra_file.remap ? path : save_info.path;
				err = save_proxy.save_file(p_preset, p_udata, save_info, extra_file.data);
				if (err != OK) {
					return err;
				}
				if (extra_file.remap) {
					do_export = false; // If remap, do not.
					path_remaps.push_back(path);
					path_remaps.push_back(extra_file.path);
				}
			}

			if (export_plugins[i]->skipped) {
				do_export = false;
			}
			export_plugins.write[i]->_clear();

			if (!do_export) {
				break;
			}
		}
		if (!do_export) {
			continue;
		}

		save_info.source_path = path; // Set it again, in case a plugin extra file changed it.

		if (has_import_file) {
			String importer_type = config->get_value("remap", "importer");

			if (importer_type == "keep") {
				save_info.path = path;
				err = save_proxy.save_file(p_preset, p_udata, save_info, FileAccess::get_file_as_bytes(path));
				if (err != OK) {
					return err;
				}

				continue;
			}

			// Before doing this, try to see if it can be customized.
			String export_path = _export_customize(path, customize_resources_plugins, customize_scenes_plugins, export_cache, export_base_path, false, collect_programs && type == "PackedScene" ? &program_dependencies : nullptr);

			if (export_path != path) {
				// It was actually customized.
				// Since the original file is likely not recognized, just use the import system.

				config->set_value("remap", "type", ResourceLoader::get_resource_type(export_path));

				// Erase all Paths.
				Vector<String> keys = config->get_section_keys("remap");
				for (const String &K : keys) {
					if (K.begins_with("path")) {
						config->erase_section_key("remap", K);
					}
				}
				// Set actual converted path.
				config->set_value("remap", "path", export_path);

				// Erase useless sections.
				if (config->has_section("deps")) {
					config->erase_section("deps");
				}
				if (config->has_section("params")) {
					config->erase_section("params");
				}

				String import_text = config->encode_to_text();
				CharString cs = import_text.utf8();
				Vector<uint8_t> sarr;
				sarr.resize(cs.size());
				memcpy(sarr.ptrw(), cs.ptr(), sarr.size());

				save_info.path = path + ".import";
				err = save_proxy.save_file(p_preset, p_udata, save_info, sarr);
				if (err != OK) {
					return err;
				}
				// Now actual remapped file:
				save_info.path = export_path;
				err = save_proxy.save_file(p_preset, p_udata, save_info, FileAccess::get_file_as_bytes(export_path));
				if (err != OK) {
					return err;
				}
			} else {
				// File is imported and not customized, replace by what it imports.
				Vector<String> remaps = config->get_section_keys("remap");
				HashSet<String> remap_features;

				for (const String &F : remaps) {
					String remap = F;
					String feature = remap.get_slicec('.', 1);
					if (features.has(feature)) {
						remap_features.insert(feature);
					}
				}

				if (remap_features.size() > 1) {
					resolve_platform_feature_priorities(p_preset, remap_features);
				}

				err = OK;

				for (const String &F : remaps) {
					String remap = F;
					if (remap == "path") {
						save_info.path = config->get_value("remap", remap);
						err = save_proxy.save_file(p_preset, p_udata, save_info, FileAccess::get_file_as_bytes(save_info.path));
					} else if (remap.begins_with("path.")) {
						String feature = remap.get_slicec('.', 1);

						if (remap_features.has(feature)) {
							save_info.path = config->get_value("remap", remap);
							err = save_proxy.save_file(p_preset, p_udata, save_info, FileAccess::get_file_as_bytes(save_info.path));
						} else {
							// Remove paths if feature not enabled.
							config->erase_section_key("remap", remap);
						}
					}
				}

				if (err != OK) {
					return err;
				}

				// Erase useless sections.
				if (config->has_section("deps")) {
					config->erase_section("deps");
				}
				if (config->has_section("params")) {
					config->erase_section("params");
				}

				String import_text = config->encode_to_text();
				CharString cs = import_text.utf8();
				Vector<uint8_t> sarr;
				sarr.resize(cs.size());
				memcpy(sarr.ptrw(), cs.ptr(), sarr.size());

				save_info.path = path + ".import";
				err = save_proxy.save_file(p_preset, p_udata, save_info, sarr);

				if (err != OK) {
					return err;
				}
			}

#if defined(RD_ENABLED) && !defined(_3D_DISABLED)
			if (collect_exported_scenes && type == "PackedScene") {
				// A feature-dependent remap can select a different scene on the
				// player. Only inspect an unambiguous imported output.
				bool multiple = false;
				for (const String &key : config->get_section_keys("remap")) {
					if (key.begins_with("path.")) {
						multiple = true;
						break;
					}
				}
				if (!multiple && config->has_section_key("remap", "path")) {
					exported_scenes.insert(path, config->get_value("remap", "path"));
				}
			}
#endif
		} else {
			// Just store it as it comes.

			String export_path;
			if (type.is_empty()) {
				export_path = path;
			} else {
				// Customization only happens if plugins did not take care of it before.
				bool force_binary = convert_text_to_binary && (path.has_extension("tres") || path.has_extension("tscn"));
				export_path = _export_customize(path, customize_resources_plugins, customize_scenes_plugins, export_cache, export_base_path, force_binary, collect_programs && type == "PackedScene" ? &program_dependencies : nullptr);

				if (export_path != path) {
					// Add a remap entry.
					path_remaps.push_back(path);
					path_remaps.push_back(export_path);
				}
			}

			save_info.path = export_path;
			err = save_proxy.save_file(p_preset, p_udata, save_info, FileAccess::get_file_as_bytes(export_path));
			if (err != OK) {
				return err;
			}
#if defined(RD_ENABLED) && !defined(_3D_DISABLED)
			if (collect_exported_scenes && type == "PackedScene") {
				exported_scenes.insert(path, export_path);
			}
#endif
		}
	}

	customization_abort_notifier.ended = true;
	bool store_export_cache = convert_text_to_binary || !customize_resources_plugins.is_empty() || !customize_scenes_plugins.is_empty();
	if (store_export_cache) {
		// Finish every plugin, including those with outstanding workers, before returning the first failure.
		Error finalize_error = OK;
		for (Ref<EditorExportPlugin> &plugin : customize_resources_plugins) {
			bool cacheable = true;
			const Error result = plugin->_end_customize_resources(cacheable);
			store_export_cache &= cacheable;
			if (finalize_error == OK) {
				finalize_error = result;
			}
		}

		for (Ref<EditorExportPlugin> &plugin : customize_scenes_plugins) {
			plugin->_end_customize_scenes();
		}

		if (finalize_error != OK) {
			// Discard files already queued by finalizers so they cannot leak into the next export.
			for (const Ref<EditorExportPlugin> &plugin : export_plugins) {
				plugin->_clear();
			}
			return finalize_error;
		}
	}

	// Add any files that might've been defined during the final steps of the export plugins.
	err = add_shared_objects_and_extra_files_from_export_plugins(save_info.file_index);
	if (err != OK) {
		return err;
	}

	//save config!

	Vector<String> custom_list;

	if (!p_preset->get_custom_features().is_empty()) {
		Vector<String> tmp_custom_list = p_preset->get_custom_features().split(",");

		for (int i = 0; i < tmp_custom_list.size(); i++) {
			String f = tmp_custom_list[i].strip_edges();
			if (!f.is_empty()) {
				custom_list.push_back(f);
			}
		}
	}
	for (int i = 0; i < export_plugins.size(); i++) {
		custom_list.append_array(export_plugins[i]->_get_export_features(Ref<EditorExportPlatform>(this), p_debug));
	}

	if (path_remaps.size()) {
		for (int i = 0; i < path_remaps.size(); i += 2) {
			const String &from = path_remaps[i];
			const String &to = path_remaps[i + 1];
			String remap_file = "[remap]\n\npath=\"" + to.c_escape() + "\"\n";
			CharString utf8 = remap_file.utf8();
			Vector<uint8_t> new_file;
			new_file.resize(utf8.length());
			for (int j = 0; j < utf8.length(); j++) {
				new_file.write[j] = utf8[j];
			}

			save_info.path = from + ".remap";
			save_info.source_path = from;
			err = save_proxy.save_file(p_preset, p_udata, save_info, new_file);
			if (err != OK) {
				return err;
			}
		}
	}

	const FilteredCache filtered_cache = _get_filtered_cache(paths);

	Vector<String> forced_export = get_forced_export_files(p_preset);
	for (const String &file : forced_export) {
		Vector<uint8_t> array;

		if (file == GDExtension::get_extension_list_config_file()) {
			array = filtered_cache.extension_list;
		} else if (file == ProjectSettings::get_singleton()->get_global_class_list_path()) {
			array = filtered_cache.global_class_list;
		} else {
			array = FileAccess::get_file_as_bytes(file);
		}

		if (array.is_empty()) {
			continue;
		}

		save_info.path = file;
		save_info.source_path = file;
		err = save_proxy.save_file(p_preset, p_udata, save_info, array);
		if (err != OK) {
			return err;
		}
	}

	String uid_cache_file_path = ResourceUID::get_cache_file();
	save_info.path = uid_cache_file_path;
	save_info.source_path = uid_cache_file_path;
	err = save_proxy.save_file(p_preset, p_udata, save_info, filtered_cache.uids);
	if (err != OK) {
		return err;
	}

	Dictionary int_export = get_internal_export_files(p_preset, p_debug);
	for (const KeyValue<Variant, Variant> &int_export_kv : int_export) {
		save_info.path = int_export_kv.key;
		save_info.source_path = save_info.path;
		err = save_proxy.save_file(p_preset, p_udata, save_info, int_export_kv.value);
		if (err != OK) {
			return err;
		}
	}

	String config_file = "project.binary";
	String engine_cfb = EditorPaths::get_singleton()->get_temp_dir().path_join("tmp" + config_file);
	ProjectSettings::CustomMap custom_map = get_custom_project_settings(p_preset);
#ifdef RD_ENABLED
	if (collect_programs) {
		Dictionary particle_inventory;
		Dictionary native_inventory;
		for (const KeyValue<String, FileExportCache> &entry : export_cache) {
			if (entry.value.used && !entry.value.native_layouts.is_empty() && paths.has(entry.key)) {
				native_inventory[entry.key] = entry.value.native_layouts;
			}
			if (entry.value.used && !entry.value.particle_programs.is_empty() && paths.has(entry.key)) {
				particle_inventory[entry.key] = entry.value.particle_programs;
			}
		}
		if (!particle_inventory.is_empty()) {
			custom_map["rendering/pipeline_compilation/_particle_inventory"] = particle_inventory;
		}
		if (!native_inventory.is_empty()) {
			custom_map["rendering/pipeline_compilation/_native_inventory"] = native_inventory;
		}
	}
#endif
#if defined(RD_ENABLED) && !defined(_3D_DISABLED)
	if (pipeline_all_scenes && !exported_scenes.is_empty()) {
		PackedStringArray scenes;
		for (const KeyValue<String, String> &scene : exported_scenes) {
			scenes.push_back(scene.key);
		}
		scenes.sort(); // The same project gives the same file.
		pipeline_groups["@all"] = scenes;
	}
	if (!pipeline_groups.is_empty()) {
		Dictionary unavailable;
		unavailable["version"] = 2;
		unavailable["shaders"] = Array();
		unavailable["surfaces"] = PackedInt64Array();
		unavailable["unsupported_materials"] = 0;
		unavailable["uninspected_scenes"] = 0;
		unavailable["unavailable_scenes"] = 1;
		// The child may precede or follow the parent in the pack. Inspect only
		// reachable outputs, once per export, including customization cache hits.
		HashMap<String, Dictionary> descriptions;
		HashMap<String, PackedStringArray> instances;
		SceneState::PipelinePreloadDiagnostics diagnostics;
		const Dictionary samples = bool(get_project_setting(p_preset, "rendering/pipeline_compilation/use_development_samples")) ? ScenePipelineSamples::read_for_export(paths) : Dictionary();
		const bool allow_embedded_shader_source = !p_preset->get_enc_pck();
		Dictionary catalog;
		for (const KeyValue<Variant, Variant> &group : pipeline_groups) {
			if (group.key.get_type() != Variant::STRING) {
				add_message(EXPORT_MESSAGE_WARNING, TTR("Pipeline Compilation"), TTR("Group names in rendering/pipeline_compilation/scene_groups must be strings."));
				continue;
			}
			const bool valid_list = group.value.get_type() == Variant::PACKED_STRING_ARRAY || group.value.get_type() == Variant::ARRAY;
			const Array scenes = valid_list ? Array(group.value) : Array();
			bool invalid_config = !valid_list;
			HashSet<String> seen;
			LocalVector<String> queue;
			Array entries;
			for (const Variant &value : scenes) {
				if (value.get_type() != Variant::STRING) {
					invalid_config = true;
					continue;
				}
				queue.push_back(value);
			}
			for (uint32_t i = 0; i < queue.size(); i++) {
				const String scene = queue[i];
				if (seen.has(scene)) {
					continue;
				}
				seen.insert(scene);
				if (!descriptions.has(scene)) {
					const String *output = exported_scenes.getptr(scene);
					if (output && !output->is_empty()) {
						Ref<PackedScene> packed = ResourceLoader::load(*output, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE);
						if (packed.is_valid()) {
							descriptions.insert(scene, packed->get_state()->get_pipeline_preload_data(instances[scene], exported_scenes, scene, allow_embedded_shader_source, diagnostics));
						}
					}
				}
				if (!descriptions.has(scene)) {
					// Record the failure once per path, even if several groups use it.
					String warning;
					if (!scene.is_resource_file() || scene.simplify_path() != scene || !FileAccess::exists(scene)) {
						warning = vformat(TTR("Scene path \"%s\" in rendering/pipeline_compilation/scene_groups is invalid or does not exist."), scene);
					} else if (ResourceLoader::get_resource_type(scene) != "PackedScene") {
						warning = vformat(TTR("Resource \"%s\" in rendering/pipeline_compilation/scene_groups is not a PackedScene."), scene);
					} else if (!paths.has(scene)) {
						warning = vformat(TTR("Scene \"%s\" in rendering/pipeline_compilation/scene_groups is excluded by this export preset."), scene);
					} else {
						warning = vformat(TTR("Could not inspect exported scene \"%s\" in rendering/pipeline_compilation/scene_groups."), scene);
					}
					add_message(EXPORT_MESSAGE_WARNING, TTR("Pipeline Compilation"), warning);
					descriptions[scene] = unavailable;
				}
				entries.push_back(descriptions[scene]);
				if (samples.has(scene) && descriptions[scene].get("unavailable_scenes", 1) == Variant(0)) {
					entries.append_array(samples[scene]);
				}
				if (const PackedStringArray *children = instances.getptr(scene)) {
					for (const String &child : *children) {
						queue.push_back(child);
					}
				}
			}
			if (invalid_config) {
				add_message(EXPORT_MESSAGE_WARNING, TTR("Pipeline Compilation"), vformat(TTR("Group \"%s\" in rendering/pipeline_compilation/scene_groups must contain an array of scene paths."), group.key));
				entries.push_back(unavailable);
			}
			catalog[group.key] = entries;
		}
		for (const String &issue : diagnostics.omissions) {
			add_message(EXPORT_MESSAGE_INFO, TTR("Pipeline Compilation"), issue);
		}
		if (diagnostics.truncated) {
			add_message(EXPORT_MESSAGE_INFO, TTR("Pipeline Compilation"), TTR("Additional pipeline coverage diagnostics were omitted."));
		}
		if (!diagnostics.first_encrypted_shader.is_empty()) {
			add_message(EXPORT_MESSAGE_WARNING, TTR("Pipeline Compilation"), vformat(TTR("Pipeline groups have partial coverage. Pack encryption is enabled, so embedded shader sources were omitted from project.binary. First occurrence at %s."), diagnostics.first_encrypted_shader));
		}
		// An extension may create geometry directly in RenderingServer, with
		// no scene node to attribute it to. Keep those observations separate.
		if (samples.has("@rd")) {
			Array shared = catalog.get("@recorded", Array());
			shared.append_array(samples["@rd"]);
			catalog["@recorded"] = shared;
		}
		custom_map["rendering/pipeline_compilation/_scene_inventory"] = catalog;
	}
#endif
	ProjectSettings::get_singleton()->save_custom(engine_cfb, custom_map, custom_list);
	Vector<uint8_t> data = FileAccess::get_file_as_bytes(engine_cfb);
	DirAccess::remove_file_or_error(engine_cfb);

	save_info.path = "res://" + config_file;
	save_info.source_path = "res://project.godot";
	err = save_proxy.save_file(p_preset, p_udata, save_info, data);
	if (err != OK) {
		return err;
	}

	if (p_remove_func) {
		for (const String &path : PackedData::get_singleton()->get_file_paths()) {
			if (!save_proxy.has_saved(path)) {
				err = p_remove_func(p_preset, p_udata, path);
				if (err != OK) {
					return err;
				}
			}
		}
	}

	// A cache hit skips the customization plugins, including shader baking. Only publish the
	// new entries after the plugins have finished and the final saves have checked for Cancel.
	if (store_export_cache) {
		const String fcache = export_base_path.path_join("file_cache");
		Ref<FileAccess> f = FileAccess::open(fcache, FileAccess::WRITE);
		if (f.is_valid()) {
			for (const KeyValue<String, FileExportCache> &E : export_cache) {
				if (E.value.used) {
					const String layouts = E.value.native_layouts.is_empty() ? String() : CoreBind::Marshalls::get_singleton()->variant_to_base64(E.value.native_layouts);
					f->store_line(E.key + "::" + E.value.source_md5 + "::" + itos(E.value.source_modified_time) + "::" + E.value.saved_path + "::" + String(",").join(E.value.particle_programs) + "::" + layouts + "::" + E.value.scene_program_hash);
				}
			}
		} else {
			ERR_PRINT("Error opening export file cache: " + fcache);
		}
	}

	return OK;
}

// Used by the main export function to filter excluded global classes, extensions
// and UIDs based on excluded resources configured in the export preset.
EditorExportPlatform::FilteredCache EditorExportPlatform::_get_filtered_cache(const HashSet<String> &p_paths) {
	FilteredCache result;

	HashSet<String> extension_list_lines;
	Ref<FileAccess> ext_file = FileAccess::open(GDExtension::get_extension_list_config_file(), FileAccess::READ);
	if (ext_file.is_valid()) {
		while (!ext_file->eof_reached()) {
			String line = ext_file->get_line().strip_edges();
			extension_list_lines.insert(line);
		}
	}

	HashMap<String, Dictionary> class_by_path;
	Ref<ConfigFile> global_class_cf;
	global_class_cf.instantiate();
	if (global_class_cf->load(ProjectSettings::get_singleton()->get_global_class_list_path()) == OK) {
		Array original_list = global_class_cf->get_value("", "list", Array());
		class_by_path.reserve(original_list.size());
		for (const Variant &item : original_list) {
			const Dictionary &class_dict = item;
			ERR_CONTINUE(!class_dict.has("path"));
			class_by_path[class_dict["path"]] = class_dict;
		}
	}

	Vector<String> extension_lines;
	Array global_class_list;
	Vector<Pair<ResourceUID::ID, String>> uid_entries;
	extension_lines.reserve(extension_list_lines.size());
	global_class_list.reserve(class_by_path.size());
	uid_entries.reserve(p_paths.size());

	for (const String &path : p_paths) {
		if (extension_list_lines.has(path)) {
			extension_lines.push_back(path);
		}
		if (class_by_path.has(path)) {
			global_class_list.push_back(class_by_path[path]);
		}
		ResourceUID::ID uid = EditorFileSystem::get_singleton()->get_file_uid(path);
		if (uid != ResourceUID::INVALID_ID) {
			uid_entries.push_back(Pair<ResourceUID::ID, String>(uid, path));
		}
	}

	// Encode extensions.
	for (const String &line : extension_lines) {
		result.extension_list.append_array(line.to_utf8_buffer());
		result.extension_list.append('\n');
	}

	// Encode global classes.
	global_class_cf->set_value("", "list", global_class_list);
	result.global_class_list = global_class_cf->encode_to_text().to_utf8_buffer();

	// Encode UIDs.
	result.uids = ResourceUID::encode_binary_cache(uid_entries);

	return result;
}

Error EditorExportPlatform::_pack_add_shared_object(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SharedObject &p_so) {
	PackData *pack_data = (PackData *)p_userdata;
	if (pack_data->so_files) {
		pack_data->so_files->push_back(p_so);
	}

	return OK;
}

Error EditorExportPlatform::_remove_pack_file(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const String &p_path) {
	PackData *pd = (PackData *)p_userdata;

	SavedData sd;
	sd.path_utf8 = p_path.utf8();
	sd.ofs = pd->f->get_position();
	sd.size = 0;
	sd.removal = true;

	// This padding will likely never be added, as we should already be aligned when removals are added.
	int pad = _get_pad(PCK_PADDING, pd->f->get_position());
	for (int i = 0; i < pad; i++) {
		pd->f->store_8(0);
	}

	sd.md5.resize_initialized(16);

	pd->file_ofs.push_back(sd);

	return OK;
}

Error EditorExportPlatform::_zip_add_shared_object(const Ref<EditorExportPreset> &p_preset, void *p_userdata, const SharedObject &p_so) {
	ZipData *zip_data = (ZipData *)p_userdata;
	if (zip_data->so_files) {
		zip_data->so_files->push_back(p_so);
	}

	return OK;
}

void EditorExportPlatform::zip_folder_recursive(zipFile &p_zip, const String &p_root_path, const String &p_folder, const String &p_pkg_name) {
	String dir = p_folder.is_empty() ? p_root_path : p_root_path.path_join(p_folder);

	Ref<DirAccess> da = DirAccess::open(dir);
	ERR_FAIL_COND(da.is_null());

	da->list_dir_begin();
	String f = da->get_next();
	while (!f.is_empty()) {
		if (f == "." || f == "..") {
			f = da->get_next();
			continue;
		}
		if (da->is_link(f)) {
			OS::DateTime dt = OS::get_singleton()->get_datetime();

			zip_fileinfo zipfi;
			zipfi.tmz_date.tm_year = dt.year;
			zipfi.tmz_date.tm_mon = dt.month - 1; // Note: "tm" month range - 0..11, Godot month range - 1..12, https://www.cplusplus.com/reference/ctime/tm/
			zipfi.tmz_date.tm_mday = dt.day;
			zipfi.tmz_date.tm_hour = dt.hour;
			zipfi.tmz_date.tm_min = dt.minute;
			zipfi.tmz_date.tm_sec = dt.second;
			zipfi.dosDate = 0;
			// 0120000: symbolic link type
			// 0000755: permissions rwxr-xr-x
			// 0000644: permissions rw-r--r--
			uint32_t _mode = 0120644;
			zipfi.external_fa = (_mode << 16L) | ((_mode & 0200) ? 0 : 1); // UUUUUUUUUUUUUUUU0000000000ADVSHR: Unix permissions (U) + DOS read-only flag (R).
			zipfi.internal_fa = 0;

			zipOpenNewFileInZip4(p_zip,
					p_folder.path_join(f).utf8().get_data(),
					&zipfi,
					nullptr,
					0,
					nullptr,
					0,
					nullptr,
					Z_DEFLATED,
					Z_DEFAULT_COMPRESSION,
					0,
					-MAX_WBITS,
					DEF_MEM_LEVEL,
					Z_DEFAULT_STRATEGY,
					nullptr,
					0,
					0x0314, // "version made by", 0x03 - Unix, 0x14 - ZIP specification version 2.0, required to store Unix file permissions
					1 << 11); // Bit 11 is the language encoding flag. When set, filename and comment fields must be encoded using UTF-8.

			const CharString target_utf8 = da->read_link(f).utf8();
			zipWriteInFileInZip(p_zip, target_utf8.get_data(), target_utf8.size());
			zipCloseFileInZip(p_zip);
		} else if (da->current_is_dir()) {
			zip_folder_recursive(p_zip, p_root_path, p_folder.path_join(f), p_pkg_name);
		} else {
			bool _is_executable = is_executable(dir.path_join(f));

			OS::DateTime dt = OS::get_singleton()->get_datetime();

			zip_fileinfo zipfi;
			zipfi.tmz_date.tm_year = dt.year;
			zipfi.tmz_date.tm_mon = dt.month - 1; // Note: "tm" month range - 0..11, Godot month range - 1..12, https://www.cplusplus.com/reference/ctime/tm/
			zipfi.tmz_date.tm_mday = dt.day;
			zipfi.tmz_date.tm_hour = dt.hour;
			zipfi.tmz_date.tm_min = dt.minute;
			zipfi.tmz_date.tm_sec = dt.second;
			zipfi.dosDate = 0;
			// 0100000: regular file type
			// 0000755: permissions rwxr-xr-x
			// 0000644: permissions rw-r--r--
			uint32_t _mode = (_is_executable ? 0100755 : 0100644);
			zipfi.external_fa = (_mode << 16L) | ((_mode & 0200) ? 0 : 1); // UUUUUUUUUUUUUUUU0000000000ADVSHR: Unix permissions (U) + DOS read-only flag (R).
			zipfi.internal_fa = 0;

			zipOpenNewFileInZip4(p_zip,
					p_folder.path_join(f).utf8().get_data(),
					&zipfi,
					nullptr,
					0,
					nullptr,
					0,
					nullptr,
					Z_DEFLATED,
					Z_DEFAULT_COMPRESSION,
					0,
					-MAX_WBITS,
					DEF_MEM_LEVEL,
					Z_DEFAULT_STRATEGY,
					nullptr,
					0,
					0x0314, // "version made by", 0x03 - Unix, 0x14 - ZIP specification version 2.0, required to store Unix file permissions
					1 << 11); // Bit 11 is the language encoding flag. When set, filename and comment fields must be encoded using UTF-8.

			Ref<FileAccess> fa = FileAccess::open(dir.path_join(f), FileAccess::READ);
			if (fa.is_null()) {
				add_message(EXPORT_MESSAGE_ERROR, TTR("ZIP Creation"), vformat(TTR("Could not open file to read from path \"%s\"."), dir.path_join(f)));
				return;
			}
			const int bufsize = 16384;
			uint8_t buf[bufsize];

			while (true) {
				uint64_t got = fa->get_buffer(buf, bufsize);
				if (got == 0) {
					break;
				}
				zipWriteInFileInZip(p_zip, buf, got);
			}

			zipCloseFileInZip(p_zip);
		}
		f = da->get_next();
	}
	da->list_dir_end();
}

Dictionary EditorExportPlatform::_save_pack(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, bool p_embed) {
	Vector<SharedObject> so_files;
	int64_t embedded_start = 0;
	int64_t embedded_size = 0;
	Error err_code = save_pack(p_preset, p_debug, p_path, &so_files, nullptr, nullptr, p_embed, &embedded_start, &embedded_size);

	Dictionary ret;
	ret["result"] = err_code;
	if (err_code == OK) {
		Array arr;
		for (const SharedObject &E : so_files) {
			Dictionary so;
			so["path"] = E.path;
			so["tags"] = E.tags;
			so["target_folder"] = E.target;
			arr.push_back(so);
		}
		ret["so_files"] = arr;
		if (p_embed) {
			ret["embedded_start"] = embedded_start;
			ret["embedded_size"] = embedded_size;
		}
	}

	return ret;
}

Dictionary EditorExportPlatform::_save_zip(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path) {
	Vector<SharedObject> so_files;
	Error err_code = save_zip(p_preset, p_debug, p_path, &so_files);

	Dictionary ret;
	ret["result"] = err_code;
	if (err_code == OK) {
		Array arr;
		for (const SharedObject &E : so_files) {
			Dictionary so;
			so["path"] = E.path;
			so["tags"] = E.tags;
			so["target_folder"] = E.target;
			arr.push_back(so);
		}
		ret["so_files"] = arr;
	}

	return ret;
}

Dictionary EditorExportPlatform::_save_pack_patch(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path) {
	Vector<SharedObject> so_files;
	Error err_code = save_pack_patch(p_preset, p_debug, p_path, &so_files);

	Dictionary ret;
	ret["result"] = err_code;
	if (err_code == OK) {
		Array arr;
		for (const SharedObject &E : so_files) {
			Dictionary so;
			so["path"] = E.path;
			so["tags"] = E.tags;
			so["target_folder"] = E.target;
			arr.push_back(so);
		}
		ret["so_files"] = arr;
	}

	return ret;
}

Dictionary EditorExportPlatform::_save_zip_patch(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path) {
	Vector<SharedObject> so_files;
	Error err_code = save_zip_patch(p_preset, p_debug, p_path, &so_files);

	Dictionary ret;
	ret["result"] = err_code;
	if (err_code == OK) {
		Array arr;
		for (const SharedObject &E : so_files) {
			Dictionary so;
			so["path"] = E.path;
			so["tags"] = E.tags;
			so["target_folder"] = E.target;
			arr.push_back(so);
		}
		ret["so_files"] = arr;
	}

	return ret;
}

bool EditorExportPlatform::_store_header(Ref<FileAccess> p_fd, bool p_enc, bool p_sparse, uint64_t &r_file_base_ofs, uint64_t &r_dir_base_ofs, const String &p_salt) {
	p_fd->store_32(PACK_HEADER_MAGIC);
	p_fd->store_32(PACK_FORMAT_VERSION);
	p_fd->store_32(GODOT_VERSION_MAJOR);
	p_fd->store_32(GODOT_VERSION_MINOR);
	p_fd->store_32(GODOT_VERSION_PATCH);

	uint32_t pack_flags = PACK_REL_FILEBASE;
	if (p_enc) {
		pack_flags |= PACK_DIR_ENCRYPTED;
	}
	if (p_sparse) {
		pack_flags |= PACK_SPARSE_BUNDLE;
	}
	p_fd->store_32(pack_flags); // Flags.

	r_file_base_ofs = p_fd->get_position();
	p_fd->store_64(0); // Files base offset.

	r_dir_base_ofs = p_fd->get_position();
	p_fd->store_64(0); // Directory offset.

	if (p_enc && p_sparse && p_salt.length() == 32) {
		CharString cs = p_salt.latin1();
		p_fd->store_buffer((const uint8_t *)cs.ptr(), 32);
	} else {
		for (int i = 0; i < 8; i++) {
			// Reserved.
			p_fd->store_32(0);
		}
	}

	for (int i = 0; i < 8; i++) {
		// Reserved.
		p_fd->store_32(0);
	}
	return true;
}

bool EditorExportPlatform::_encrypt_and_store_directory(Ref<FileAccess> p_fd, PackData &p_pack_data, const Vector<uint8_t> &p_key, uint64_t p_seed, uint64_t p_file_base) {
	Ref<FileAccessEncrypted> fae;
	Ref<FileAccess> fhead = p_fd;

	fhead->store_32(p_pack_data.file_ofs.size()); //amount of files

	if (!p_key.is_empty()) {
		uint64_t seed = p_seed;
		fae.instantiate();
		if (fae.is_null()) {
			return false;
		}

		Vector<uint8_t> iv;
		if (seed != 0) {
			for (int i = 0; i < p_pack_data.file_ofs.size(); i++) {
				for (int64_t j = 0; j < p_pack_data.file_ofs[i].path_utf8.length(); j++) {
					seed = ((seed << 5) + seed) ^ p_pack_data.file_ofs[i].path_utf8.get_data()[j];
				}
				for (int64_t j = 0; j < p_pack_data.file_ofs[i].md5.size(); j++) {
					seed = ((seed << 5) + seed) ^ p_pack_data.file_ofs[i].md5[j];
				}
				seed = ((seed << 5) + seed) ^ (p_pack_data.file_ofs[i].ofs - p_file_base);
				seed = ((seed << 5) + seed) ^ p_pack_data.file_ofs[i].size;
			}

			RandomPCG rng = RandomPCG(seed);
			iv.resize(16);
			for (int i = 0; i < 16; i++) {
				iv.write[i] = rng.rand() % 256;
			}
		}

		Error err = fae->open_and_parse(fhead, p_key, FileAccessEncrypted::MODE_WRITE_AES256, false, iv);
		if (err != OK) {
			return false;
		}

		fhead = fae;
	}
	for (int i = 0; i < p_pack_data.file_ofs.size(); i++) {
		uint32_t string_len = p_pack_data.file_ofs[i].path_utf8.length();
		uint32_t pad = _get_pad(4, string_len);

		fhead->store_32(string_len + pad);
		fhead->store_buffer((const uint8_t *)p_pack_data.file_ofs[i].path_utf8.get_data(), string_len);
		for (uint32_t j = 0; j < pad; j++) {
			fhead->store_8(0);
		}

		fhead->store_64(p_pack_data.file_ofs[i].ofs - p_file_base);
		fhead->store_64(p_pack_data.file_ofs[i].size); // pay attention here, this is where file is
		fhead->store_buffer(p_pack_data.file_ofs[i].md5.ptr(), 16); //also save md5 for file
		uint32_t flags = 0;
		if (p_pack_data.file_ofs[i].encrypted) {
			flags |= PACK_FILE_ENCRYPTED;
		}
		if (p_pack_data.file_ofs[i].removal) {
			flags |= PACK_FILE_REMOVAL;
		}
		if (p_pack_data.file_ofs[i].delta) {
			flags |= PACK_FILE_DELTA;
		}
		fhead->store_32(flags);
	}

	if (fae.is_valid()) {
		fhead.unref();
		fae.unref();
	}
	return true;
}

Error EditorExportPlatform::save_pack(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, Vector<SharedObject> *p_so_files, SaveFileFunction p_save_func, RemoveFileFunction p_remove_func, bool p_embed, int64_t *r_embedded_start, int64_t *r_embedded_size) {
	EditorProgress ep("savepack", TTR("Packing"), 102, true);

	if (p_save_func == nullptr) {
		p_save_func = _save_pack_file;
	}

	// Create the temporary export directory if it doesn't exist.
	Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
	da->make_dir_recursive(EditorPaths::get_singleton()->get_temp_dir());

	Ref<FileAccess> f;
	int64_t embed_pos = 0;
	if (!p_embed) {
		// Regular output to separate PCK file.
		f = FileAccess::open(p_path, FileAccess::WRITE);
		if (f.is_null()) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Save PCK"), vformat(TTR("Can't open file for writing at path \"%s\"."), p_path));
			return ERR_CANT_CREATE;
		}
	} else {
		// Append to executable.
		f = FileAccess::open(p_path, FileAccess::READ_WRITE);
		if (f.is_null()) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Save PCK"), vformat(TTR("Can't open file for reading-writing at path \"%s\"."), p_path));
			return ERR_FILE_CANT_OPEN;
		}

		f->seek_end();
		embed_pos = f->get_position();

		if (r_embedded_start) {
			*r_embedded_start = embed_pos;
		}

		// Ensure embedded PCK starts at a 64-bit multiple
		int pad = _get_pad(8, f->get_position());
		for (int i = 0; i < pad; i++) {
			f->store_8(0);
		}
	}

	int64_t pck_start_pos = f->get_position();
	uint64_t file_base_ofs = 0;
	uint64_t dir_base_ofs = 0;

	_store_header(f, p_preset->get_enc_pck() && p_preset->get_enc_directory(), false, file_base_ofs, dir_base_ofs, String());

	// Align for first file.
	int file_padding = _get_pad(PCK_PADDING, f->get_position());
	for (int i = 0; i < file_padding; i++) {
		f->store_8(0);
	}

	uint64_t file_base = f->get_position();
	f->seek(file_base_ofs);
	f->store_64(file_base - pck_start_pos); // Update files base.
	f->seek(file_base);

	// Write files.
	PackData pd;
	pd.ep = &ep;
	pd.f = f;
	pd.so_files = p_so_files;
	pd.path = p_path;

	Error err = export_project_files(p_preset, p_debug, p_save_func, p_remove_func, &pd, _pack_add_shared_object);

	if (err != OK) {
		// ERR_SKIP: canceled by the user, not a failure (as save_zip()).
		if (err != ERR_SKIP) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Save PCK"), TTR("Failed to export project files."));
		}
		return err;
	}

	if (pd.file_ofs.is_empty()) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Save PCK"), TTR("No files or changes to export."));
		return FAILED;
	}

	pd.file_ofs.sort(); // Do sort, so we can do binary search later (where ?).

	int dir_padding = _get_pad(PCK_PADDING, f->get_position());
	for (int i = 0; i < dir_padding; i++) {
		f->store_8(0);
	}

	// Write directory.
	uint64_t dir_offset = f->get_position();
	f->seek(dir_base_ofs);
	f->store_64(dir_offset - pck_start_pos);
	f->seek(dir_offset);

	Vector<uint8_t> key;
	if (p_preset->get_enc_pck() && p_preset->get_enc_directory()) {
		key = p_preset->resolve_script_encryption_key();
	}

	if (!_encrypt_and_store_directory(f, pd, key, p_preset->get_seed(), file_base)) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Save PCK"), TTR("Can't create encrypted file."));
		return ERR_CANT_CREATE;
	}

	if (p_embed) {
		// Ensure embedded data ends at a 64-bit multiple.
		uint64_t embed_end = f->get_position() - embed_pos + 12;
		uint64_t pad = _get_pad(8, embed_end);
		for (uint64_t i = 0; i < pad; i++) {
			f->store_8(0);
		}

		uint64_t pck_size = f->get_position() - pck_start_pos;
		f->store_64(pck_size);
		f->store_32(PACK_HEADER_MAGIC);

		if (r_embedded_size) {
			*r_embedded_size = f->get_position() - embed_pos;
		}
	}
	f->close();

	return OK;
}

Error EditorExportPlatform::save_pack_patch(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, Vector<SharedObject> *p_so_files, bool p_embed, int64_t *r_embedded_start, int64_t *r_embedded_size) {
	return save_pack(p_preset, p_debug, p_path, p_so_files, _save_pack_patch_file, _remove_pack_file, p_embed, r_embedded_start, r_embedded_size);
}

Error EditorExportPlatform::save_zip(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, Vector<SharedObject> *p_so_files, SaveFileFunction p_save_func) {
	EditorProgress ep("savezip", TTR("Packing"), 102, true);

	if (p_save_func == nullptr) {
		p_save_func = _save_zip_file;
	}

	String tmppath = EditorPaths::get_singleton()->get_temp_dir().path_join("packtmp");

	Ref<FileAccess> io_fa;
	zlib_filefunc_def io = zipio_create_io(&io_fa);
	zipFile zip = zipOpen2(tmppath.utf8().get_data(), APPEND_STATUS_CREATE, nullptr, &io);

	ZipData zd;
	zd.ep = &ep;
	zd.zip = zip;
	zd.so_files = p_so_files;

	Error err = export_project_files(p_preset, p_debug, p_save_func, nullptr, &zd, _zip_add_shared_object);
	if (err != OK && err != ERR_SKIP) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Save ZIP"), TTR("Failed to export project files."));
		zipClose(zip, nullptr);
		return err;
	}

	zipClose(zip, nullptr);

	Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);

	if (zd.file_count == 0) {
		da->remove(tmppath);
		add_message(EXPORT_MESSAGE_ERROR, TTR("Save PCK"), TTR("No files or changes to export."));
		return FAILED;
	}

	err = da->rename(tmppath, p_path);
	if (err != OK) {
		da->remove(tmppath);
		add_message(EXPORT_MESSAGE_ERROR, TTR("Save ZIP"), vformat(TTR("Failed to move temporary file \"%s\" to \"%s\"."), tmppath, p_path));
		return err;
	}

	return OK;
}

Error EditorExportPlatform::save_zip_patch(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, Vector<SharedObject> *p_so_files) {
	return save_zip(p_preset, p_debug, p_path, p_so_files, _save_zip_patch_file);
}

Error EditorExportPlatform::export_pack(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<EditorExportPlatform::DebugFlags> p_flags) {
	ExportNotifier notifier(*this, p_preset, p_debug, p_path, p_flags);
	return save_pack(p_preset, p_debug, p_path);
}

Error EditorExportPlatform::export_zip(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<EditorExportPlatform::DebugFlags> p_flags) {
	ExportNotifier notifier(*this, p_preset, p_debug, p_path, p_flags);
	return save_zip(p_preset, p_debug, p_path);
}

Error EditorExportPlatform::export_pack_patch(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, const Vector<String> &p_patches, BitField<EditorExportPlatform::DebugFlags> p_flags) {
	ExportNotifier notifier(*this, p_preset, p_debug, p_path, p_flags);
	RETURN_IF_ERROR(_load_patches(p_preset, p_patches.is_empty() ? p_preset->get_patches() : p_patches));
	Error err = save_pack_patch(p_preset, p_debug, p_path);
	_unload_patches();
	return err;
}

Error EditorExportPlatform::export_zip_patch(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, const Vector<String> &p_patches, BitField<EditorExportPlatform::DebugFlags> p_flags) {
	ExportNotifier notifier(*this, p_preset, p_debug, p_path, p_flags);
	RETURN_IF_ERROR(_load_patches(p_preset, p_patches.is_empty() ? p_preset->get_patches() : p_patches));
	Error err = save_zip_patch(p_preset, p_debug, p_path);
	_unload_patches();
	return err;
}

Vector<String> EditorExportPlatform::gen_export_flags(BitField<EditorExportPlatform::DebugFlags> p_flags) {
	Vector<String> ret;
	String host = EDITOR_GET("network/debug/remote_host");
	int remote_port = (int)EDITOR_GET("network/debug/remote_port");

	if (get_name() == "Android" && EditorSettings::get_singleton()->has_setting("export/android/use_wifi_for_remote_debug") && EDITOR_GET("export/android/use_wifi_for_remote_debug")) {
		host = EDITOR_GET("export/android/wifi_remote_debug_host");
	} else if (p_flags.has_flag(DEBUG_FLAG_REMOTE_DEBUG_LOCALHOST)) {
		host = "localhost";
	}

	if (p_flags.has_flag(DEBUG_FLAG_DUMB_CLIENT)) {
		int port = EDITOR_GET("filesystem/file_server/port");
		String passwd = EDITOR_GET("filesystem/file_server/password");
		ret.push_back("--remote-fs");
		ret.push_back(host + ":" + itos(port));
		if (!passwd.is_empty()) {
			ret.push_back("--remote-fs-password");
			ret.push_back(passwd);
		}
	}

	if (p_flags.has_flag(DEBUG_FLAG_REMOTE_DEBUG)) {
		ret.push_back("--remote-debug");

		ret.push_back(get_debug_protocol() + host + ":" + String::num_int64(remote_port));

		List<String> breakpoints;
		ScriptEditor::get_singleton()->get_breakpoints(&breakpoints);

		if (breakpoints.size()) {
			ret.push_back("--breakpoints");
			String bpoints;
			for (List<String>::Element *E = breakpoints.front(); E; E = E->next()) {
				bpoints += E->get().replace(" ", "%20");
				if (E->next()) {
					bpoints += ",";
				}
			}

			ret.push_back(bpoints);
		}
	}

	if (p_flags.has_flag(DEBUG_FLAG_VIEW_COLLISIONS)) {
		ret.push_back("--debug-collisions");
	}

	if (p_flags.has_flag(DEBUG_FLAG_VIEW_NAVIGATION)) {
		ret.push_back("--debug-navigation");
	}
	return ret;
}

bool EditorExportPlatform::can_export(const Ref<EditorExportPreset> &p_preset, String &r_error, bool &r_missing_templates, bool p_debug) const {
	bool valid = true;

	String templates_error;
	valid = valid && has_valid_export_configuration(p_preset, templates_error, r_missing_templates, p_debug);

	if (!templates_error.is_empty()) {
		r_error += templates_error;
	}

	String export_plugins_warning;
	Vector<Ref<EditorExportPlugin>> export_plugins = EditorExport::get_singleton()->get_export_plugins();
	for (int i = 0; i < export_plugins.size(); i++) {
		Ref<EditorExportPlatform> export_platform = Ref<EditorExportPlatform>(this);
		if (!export_plugins[i]->supports_platform(export_platform)) {
			continue;
		}

		String plugin_warning = export_plugins.write[i]->_has_valid_export_configuration(export_platform, p_preset);
		if (!plugin_warning.is_empty()) {
			export_plugins_warning += plugin_warning;
		}
	}

	if (!export_plugins_warning.is_empty()) {
		r_error += export_plugins_warning;
	}

	String project_configuration_error;
	valid = valid && has_valid_project_configuration(p_preset, project_configuration_error);

	if (!project_configuration_error.is_empty()) {
		r_error += project_configuration_error;
	}

	return valid;
}

Error EditorExportPlatform::ssh_run_on_remote(const String &p_host, const String &p_port, const Vector<String> &p_ssh_args, const String &p_cmd_args, String *r_out, int p_port_fwd) const {
	String ssh_path = EDITOR_GET("export/ssh/ssh");
	if (ssh_path.is_empty()) {
		ssh_path = "ssh";
	}

	List<String> args;
	args.push_back("-p");
	args.push_back(p_port);
	args.push_back("-q");
	args.push_back("-o");
	args.push_back("LogLevel=error");
	args.push_back("-o");
	args.push_back("BatchMode=yes");
	args.push_back("-o");
	args.push_back("StrictHostKeyChecking=no");
	for (const String &E : p_ssh_args) {
		args.push_back(E);
	}
	if (p_port_fwd > 0) {
		args.push_back("-R");
		args.push_back(vformat("%d:localhost:%d", p_port_fwd, p_port_fwd));
	}
	args.push_back(p_host);
	args.push_back(p_cmd_args);

	String out;
	int exit_code = -1;

	if (OS::get_singleton()->is_stdout_verbose()) {
		OS::get_singleton()->print("Executing: %s", ssh_path.utf8().get_data());
		for (const String &arg : args) {
			OS::get_singleton()->print(" %s", arg.utf8().get_data());
		}
		OS::get_singleton()->print("\n");
	}

	Error err = OS::get_singleton()->execute(ssh_path, args, &out, &exit_code, true);
	if (out.is_empty()) {
		print_verbose(vformat("Exit code: %d", exit_code));
	} else {
		print_verbose(vformat("Exit code: %d, Output: %s", exit_code, out.replace("\r\n", "\n")));
	}
	if (r_out) {
		*r_out = out.replace("\r\n", "\n").get_slicec('\n', 0);
	}
	if (err != OK) {
		return err;
	} else if (exit_code != 0) {
		if (!out.is_empty()) {
			print_line(out);
		}
		return FAILED;
	}
	return OK;
}

Error EditorExportPlatform::ssh_run_on_remote_no_wait(const String &p_host, const String &p_port, const Vector<String> &p_ssh_args, const String &p_cmd_args, ProcessID *r_pid, int p_port_fwd) const {
	String ssh_path = EDITOR_GET("export/ssh/ssh");
	if (ssh_path.is_empty()) {
		ssh_path = "ssh";
	}

	List<String> args;
	args.push_back("-p");
	args.push_back(p_port);
	args.push_back("-q");
	args.push_back("-o");
	args.push_back("LogLevel=error");
	args.push_back("-o");
	args.push_back("BatchMode=yes");
	args.push_back("-o");
	args.push_back("StrictHostKeyChecking=no");
	for (const String &E : p_ssh_args) {
		args.push_back(E);
	}
	if (p_port_fwd > 0) {
		args.push_back("-R");
		args.push_back(vformat("%d:localhost:%d", p_port_fwd, p_port_fwd));
	}
	args.push_back(p_host);
	args.push_back(p_cmd_args);

	if (OS::get_singleton()->is_stdout_verbose()) {
		OS::get_singleton()->print("Executing: %s", ssh_path.utf8().get_data());
		for (const String &arg : args) {
			OS::get_singleton()->print(" %s", arg.utf8().get_data());
		}
		OS::get_singleton()->print("\n");
	}

	return OS::get_singleton()->create_process(ssh_path, args, r_pid);
}

Error EditorExportPlatform::ssh_push_to_remote(const String &p_host, const String &p_port, const Vector<String> &p_scp_args, const String &p_src_file, const String &p_dst_file) const {
	String scp_path = EDITOR_GET("export/ssh/scp");
	if (scp_path.is_empty()) {
		scp_path = "scp";
	}

	List<String> args;
	args.push_back("-P");
	args.push_back(p_port);
	args.push_back("-q");
	args.push_back("-o");
	args.push_back("LogLevel=error");
	args.push_back("-o");
	args.push_back("BatchMode=yes");
	args.push_back("-o");
	args.push_back("StrictHostKeyChecking=no");
	for (const String &E : p_scp_args) {
		args.push_back(E);
	}
	args.push_back(p_src_file);
	args.push_back(vformat("%s:%s", p_host, p_dst_file));

	String out;
	int exit_code = -1;

	if (OS::get_singleton()->is_stdout_verbose()) {
		OS::get_singleton()->print("Executing: %s", scp_path.utf8().get_data());
		for (const String &arg : args) {
			OS::get_singleton()->print(" %s", arg.utf8().get_data());
		}
		OS::get_singleton()->print("\n");
	}

	RETURN_IF_ERROR(OS::get_singleton()->execute(scp_path, args, &out, &exit_code, true));
	if (exit_code != 0) {
		if (!out.is_empty()) {
			print_line(out);
		}
		return FAILED;
	}
	return OK;
}

Array EditorExportPlatform::get_current_presets() const {
	Array ret;
	for (int i = 0; i < EditorExport::get_singleton()->get_export_preset_count(); i++) {
		Ref<EditorExportPreset> ep = EditorExport::get_singleton()->get_export_preset(i);
		if (ep->get_platform() == this) {
			ret.push_back(ep);
		}
	}
	return ret;
}

String EditorExportPlatform::simplify_path(const String &p_path) {
	if (p_path.begins_with("uid://")) {
		const String path = ResourceUID::uid_to_path(p_path);
		print_verbose(vformat(R"(UID-referenced exported file name "%s" was replaced with "%s".)", p_path, path));
		return path.simplify_path();
	} else {
		return p_path.simplify_path();
	}
}

Variant EditorExportPlatform::get_project_setting(const Ref<EditorExportPreset> &p_preset, const StringName &p_name) {
	if (p_preset.is_valid()) {
		return p_preset->get_project_setting(p_name);
	} else {
		return GLOBAL_GET(p_name);
	}
}

void EditorExportPlatform::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_os_name"), &EditorExportPlatform::get_os_name);

	ClassDB::bind_method(D_METHOD("create_preset"), &EditorExportPlatform::create_preset);

	ClassDB::bind_method(D_METHOD("find_export_template", "template_file_name"), &EditorExportPlatform::_find_export_template);
	ClassDB::bind_method(D_METHOD("get_current_presets"), &EditorExportPlatform::get_current_presets);

	ClassDB::bind_method(D_METHOD("save_pack", "preset", "debug", "path", "embed"), &EditorExportPlatform::_save_pack, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("save_zip", "preset", "debug", "path"), &EditorExportPlatform::_save_zip);
	ClassDB::bind_method(D_METHOD("save_pack_patch", "preset", "debug", "path"), &EditorExportPlatform::_save_pack_patch);
	ClassDB::bind_method(D_METHOD("save_zip_patch", "preset", "debug", "path"), &EditorExportPlatform::_save_zip_patch);

	ClassDB::bind_method(D_METHOD("gen_export_flags", "flags"), &EditorExportPlatform::gen_export_flags);

	ClassDB::bind_method(D_METHOD("export_project_files", "preset", "debug", "save_cb", "shared_cb"), &EditorExportPlatform::_export_project_files, DEFVAL(Callable()));

	ClassDB::bind_method(D_METHOD("export_project", "preset", "debug", "path", "flags", "notify"), &EditorExportPlatform::export_project, DEFVAL(0), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("export_pack", "preset", "debug", "path", "flags"), &EditorExportPlatform::export_pack, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("export_zip", "preset", "debug", "path", "flags"), &EditorExportPlatform::export_zip, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("export_pack_patch", "preset", "debug", "path", "patches", "flags"), &EditorExportPlatform::export_pack_patch, DEFVAL(PackedStringArray()), DEFVAL(0));
	ClassDB::bind_method(D_METHOD("export_zip_patch", "preset", "debug", "path", "patches", "flags"), &EditorExportPlatform::export_zip_patch, DEFVAL(PackedStringArray()), DEFVAL(0));

	ClassDB::bind_method(D_METHOD("clear_messages"), &EditorExportPlatform::clear_messages);
	ClassDB::bind_method(D_METHOD("add_message", "type", "category", "message"), &EditorExportPlatform::add_message);
	ClassDB::bind_method(D_METHOD("get_message_count"), &EditorExportPlatform::get_message_count);

	ClassDB::bind_method(D_METHOD("get_message_type", "index"), &EditorExportPlatform::_get_message_type);
	ClassDB::bind_method(D_METHOD("get_message_category", "index"), &EditorExportPlatform::_get_message_category);
	ClassDB::bind_method(D_METHOD("get_message_text", "index"), &EditorExportPlatform::_get_message_text);
	ClassDB::bind_method(D_METHOD("get_worst_message_type"), &EditorExportPlatform::get_worst_message_type);

	ClassDB::bind_method(D_METHOD("ssh_run_on_remote", "host", "port", "ssh_arg", "cmd_args", "output", "port_fwd"), &EditorExportPlatform::_ssh_run_on_remote, DEFVAL(Array()), DEFVAL(-1));
	ClassDB::bind_method(D_METHOD("ssh_run_on_remote_no_wait", "host", "port", "ssh_args", "cmd_args", "port_fwd"), &EditorExportPlatform::_ssh_run_on_remote_no_wait, DEFVAL(-1));
	ClassDB::bind_method(D_METHOD("ssh_push_to_remote", "host", "port", "scp_args", "src_file", "dst_file"), &EditorExportPlatform::ssh_push_to_remote);

	ClassDB::bind_method(D_METHOD("get_internal_export_files", "preset", "debug"), &EditorExportPlatform::get_internal_export_files);

	ClassDB::bind_static_method("EditorExportPlatform", D_METHOD("get_forced_export_files", "preset"), &EditorExportPlatform::get_forced_export_files, DEFVAL(Ref<EditorExportPreset>()));

	BIND_ENUM_CONSTANT(EXPORT_MESSAGE_NONE);
	BIND_ENUM_CONSTANT(EXPORT_MESSAGE_INFO);
	BIND_ENUM_CONSTANT(EXPORT_MESSAGE_WARNING);
	BIND_ENUM_CONSTANT(EXPORT_MESSAGE_ERROR);

	BIND_BITFIELD_FLAG(DEBUG_FLAG_DUMB_CLIENT);
	BIND_BITFIELD_FLAG(DEBUG_FLAG_REMOTE_DEBUG);
	BIND_BITFIELD_FLAG(DEBUG_FLAG_REMOTE_DEBUG_LOCALHOST);
	BIND_BITFIELD_FLAG(DEBUG_FLAG_VIEW_COLLISIONS);
	BIND_BITFIELD_FLAG(DEBUG_FLAG_VIEW_NAVIGATION);
}
