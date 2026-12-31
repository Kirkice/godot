/**************************************************************************/
/*  mcp_service.h                                                         */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietz, Ariel Manzur.                    */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to do so, subject to the following conditions:          */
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

#pragma once

#include "core/io/tcp_server.h"
#include "scene/main/node.h"

class MCPService : public Node {
	GDCLASS(MCPService, Node);

	Array public_tools;
	HashMap<String, bool> tool_requires_confirmation;

	// One outstanding HTTP request owns a child node or a Rust plugin callback.
	Node *pending_operation = nullptr;
	Callable pending_rust_done;
	Variant pending_request_id;
	uint64_t pending_deadline = 0;
	Dictionary pending_review;
	ObjectID reviewed_scene;
	String session_token;
	uint64_t session_deadline = 0;
	ObjectID revoke_button;
	CharString response_bytes;
	int response_offset = 0;

	struct FileWrite {
		String path;
		Ref<Resource> resource;
		String text; // Script source or application/run/main_scene for non-resource writes.
	};

	struct TransactionFile {
		String path;
		PackedByteArray backup_data;
		bool existed = false;
		String written_hash;
		String main_scene;
		String written_main_scene;

		bool snapshot(const String &p_path);
		bool matches_write() const;
		bool restore() const;
	};

	struct AuditEntry {
		String timestamp;
		String method;
		String outcome;
		String detail;
	};

	Ref<TCPServer> server;
	Ref<StreamPeerTCP> client;
	PackedByteArray client_buffer;
	int header_end = -1;
	String bind_address;
	int requested_port = 0;
	Vector<AuditEntry> audit_entries;
	int port = 0;
	int request_count = 0;
	String transaction_id;
	String transaction_label;
	bool case_sensitive_paths = true;
	bool require_confirmation = true;
	uint64_t connection_generation = 0;
	String pending_confirmation_id;
	String pending_confirmation_tool;
	uint64_t pending_confirmation_started_msec = 0;
	String approved_confirmation_tool;
	HashMap<String, TransactionFile> transaction_files;
	String pending_camera_capture_path;
	String pending_camera_capture_camera_path;
	String pending_camera_capture_scene_path;

	void _append_audit(const String &p_method, const String &p_outcome, const String &p_detail);
	void _send_response(int p_status, const Dictionary &p_body);
	void _handle_request(const String &p_request);
	Dictionary _make_error(const Variant &p_id, int p_code, const String &p_message) const;
	Dictionary _handle_rpc(const Dictionary &p_request);
	Dictionary _make_status_result() const;
	void _review_request(const Dictionary &p_request);
	void _resolve_review(bool p_approved, bool p_trust);
	void _revoke_session();
	void _execute(const Variant &p_id, const String &p_code, bool p_grant, bool p_trusted = false);
	void _tool_compiled(const Dictionary &p_result, const String &p_error, uint64_t p_connection, bool p_grant, bool p_trusted);
	void _begin_operation(Node *p_operation, const Variant &p_id, uint64_t p_timeout_ms);
	void _finish_operation(const Dictionary &p_result, const String &p_error);
	void _finish_rust_operation(const Dictionary &p_result, const String &p_error, uint64_t p_connection);
	void _cancel_operation();
	void _respond(const Dictionary &p_response, const String &p_method);
	void _flush_response();
	String _path_key(const String &p_path) const;
	String _project_file_path(const String &p_path) const;
	Dictionary _write_files(const Variant &p_id, const Vector<FileWrite> &p_writes);
	String _scene_write_error(const String &p_scene_path) const;
	void _refresh_files(const Vector<String> &p_paths);
	Dictionary _mutate_scene(const Variant &p_id, const String &p_name, const Dictionary &p_args);
	Dictionary _apply_scene_operation(const Variant &p_id, Node *p_root, const String &p_action, const Dictionary &p_args) const;
	bool _is_project_path(const String &p_path) const;
	Dictionary _tool_response(const Variant &p_id, const Dictionary &p_result) const;
	void _clear_client();
	void _on_camera_screenshot(int64_t p_width, int64_t p_height, const String &p_embedded_path, const Rect2i &p_rect, const String &p_output_path);

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	void start(const String &p_bind_address, int p_port, bool p_require_confirmation);
	void stop();
	bool is_running() const { return server.is_valid() && server->is_listening(); }
	String get_endpoint() const;

	MCPService();
	~MCPService();
};
