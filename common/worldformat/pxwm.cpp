/*
 * PrimeXT World Map (PXWM) v1 format support.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "pxwm.h"

#include <lz4.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <sstream>
#include <unordered_map>
#include <set>

namespace pxwm
{
	namespace
	{
		constexpr double kBoundsEpsilon = 1e-3;
		constexpr uint32_t kInfoPayloadSize = 4 + 4 + 24 + 24 + 24;
		constexpr uint32_t kMaxPatchAxis = 32;

		bool SetError(std::string &error, const std::string &message)
		{
			error = message;
			return false;
		}

		bool IsFinite(double value)
		{
			return std::isfinite(value);
		}

		bool IsFinite3(const double v[3])
		{
			return IsFinite(v[0]) && IsFinite(v[1]) && IsFinite(v[2]);
		}

		bool IsFinite3f(const float v[3])
		{
			return IsFinite(double(v[0])) && IsFinite(double(v[1])) && IsFinite(double(v[2]));
		}

		uint32_t Crc32(const uint8_t *data, size_t size)
		{
			static uint32_t table[256];
			static bool initialized = false;
			if (!initialized)
			{
				for (uint32_t i = 0; i < 256; ++i)
				{
					uint32_t c = i;
					for (int k = 0; k < 8; ++k)
						c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
					table[i] = c;
				}
				initialized = true;
			}
			uint32_t crc = 0xFFFFFFFFu;
			for (size_t i = 0; i < size; ++i)
				crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
			return crc ^ 0xFFFFFFFFu;
		}

		class ByteWriter
		{
		public:
			std::vector<uint8_t> data;

			void U8(uint8_t v) { data.push_back(v); }
			void U16(uint16_t v)
			{
				data.push_back(uint8_t(v & 0xFF));
				data.push_back(uint8_t((v >> 8) & 0xFF));
			}
			void U32(uint32_t v)
			{
				for (int i = 0; i < 4; ++i)
					data.push_back(uint8_t((v >> (i * 8)) & 0xFF));
			}
			void U64(uint64_t v)
			{
				for (int i = 0; i < 8; ++i)
					data.push_back(uint8_t((v >> (i * 8)) & 0xFF));
			}
			void F32(float v)
			{
				uint32_t bits = 0;
				static_assert(sizeof(float) == sizeof(uint32_t), "IEEE float required");
				std::memcpy(&bits, &v, sizeof(bits));
				U32(bits);
			}
			void F64(double v)
			{
				uint64_t bits = 0;
				static_assert(sizeof(double) == sizeof(uint64_t), "IEEE double required");
				std::memcpy(&bits, &v, sizeof(bits));
				U64(bits);
			}
			void Bytes(const void *ptr, size_t size)
			{
				const uint8_t *p = static_cast<const uint8_t *>(ptr);
				data.insert(data.end(), p, p + size);
			}
			void PadTo(size_t alignment)
			{
				while ((data.size() % alignment) != 0)
					data.push_back(0);
			}
			size_t Size() const { return data.size(); }
		};

		class ByteReader
		{
		public:
			ByteReader(const uint8_t *ptr, size_t size) : data(ptr), length(size) {}

			bool U8(uint8_t &v)
			{
				if (position + 1 > length) return false;
				v = data[position++];
				return true;
			}
			bool U16(uint16_t &v)
			{
				if (position + 2 > length) return false;
				v = uint16_t(data[position]) | (uint16_t(data[position + 1]) << 8);
				position += 2;
				return true;
			}
			bool U32(uint32_t &v)
			{
				if (position + 4 > length) return false;
				v = 0;
				for (int i = 0; i < 4; ++i)
					v |= uint32_t(data[position + i]) << (i * 8);
				position += 4;
				return true;
			}
			bool U64(uint64_t &v)
			{
				if (position + 8 > length) return false;
				v = 0;
				for (int i = 0; i < 8; ++i)
					v |= uint64_t(data[position + i]) << (i * 8);
				position += 8;
				return true;
			}
			bool F32(float &v)
			{
				uint32_t bits = 0;
				if (!U32(bits)) return false;
				std::memcpy(&v, &bits, sizeof(v));
				return true;
			}
			bool F64(double &v)
			{
				uint64_t bits = 0;
				if (!U64(bits)) return false;
				std::memcpy(&v, &bits, sizeof(v));
				return true;
			}
			bool Bytes(void *out, size_t size)
			{
				if (position + size > length) return false;
				std::memcpy(out, data + position, size);
				position += size;
				return true;
			}
			bool Skip(size_t size)
			{
				if (position + size > length) return false;
				position += size;
				return true;
			}
			size_t Remaining() const { return length - position; }
			size_t Position() const { return position; }
			bool AtEnd() const { return position == length; }

		private:
			const uint8_t *data = nullptr;
			size_t length = 0;
			size_t position = 0;
		};

		std::string ChunkTypeString(uint32_t type)
		{
			char buf[5] = {};
			for (int i = 0; i < 4; ++i)
				buf[i] = char((type >> (i * 8)) & 0xFF);
			return std::string(buf);
		}

		bool IsPowerOfTwo(uint32_t v)
		{
			return v != 0 && (v & (v - 1)) == 0;
		}

		bool ValidateCellSize(uint32_t cell_size)
		{
			return IsPowerOfTwo(cell_size) && cell_size >= 1024 && cell_size <= 32768;
		}

		bool ReadHeader(const uint8_t *data, size_t size, Header &header, std::string &error)
		{
			if (size < kHeaderSize)
				return SetError(error, "file smaller than PXWM header");
			if (std::memcmp(data, kMagic, 4) != 0)
				return SetError(error, "invalid PXWM magic");
			ByteReader r(data + 4, kHeaderSize - 4);
			uint32_t header_size = 0, flags = 0, chunk_count = 0, header_crc = 0;
			uint16_t version_major = 0, version_minor = 0, entry_size = 0, reserved0 = 0;
			uint64_t file_size = 0, dir_offset = 0, features_required = 0, features_optional = 0;
			uint32_t reserved1 = 0;
			if (!r.U16(version_major) || !r.U16(version_minor) || !r.U32(header_size)
				|| !r.U32(flags) || !r.U64(file_size) || !r.U64(dir_offset)
				|| !r.U32(chunk_count) || !r.U16(entry_size) || !r.U16(reserved0)
				|| !r.U64(features_required) || !r.U64(features_optional)
				|| !r.U32(header_crc) || !r.U32(reserved1))
				return SetError(error, "truncated PXWM header");
			if (version_major != kVersionMajor)
				return SetError(error, "unsupported PXWM major version");
			if (header_size != kHeaderSize)
				return SetError(error, "unsupported PXWM header size");
			if ((flags & ~1u) != 0 || (flags & 1u) == 0)
				return SetError(error, "invalid PXWM header flags (little-endian marker required)");
			if (entry_size != kDirectoryEntrySize)
				return SetError(error, "invalid PXWM chunk directory entry size");
			if (reserved0 != 0 || reserved1 != 0)
				return SetError(error, "non-zero reserved header field");
			if (file_size != size)
				return SetError(error, "PXWM header file_size does not match file size");
			if (dir_offset < header_size || (dir_offset % kChunkAlignment) != 0)
				return SetError(error, "invalid PXWM chunk directory offset");
			if (chunk_count > kMaxChunkCount)
				return SetError(error, "PXWM chunk count exceeds limit");
			uint32_t stored_crc = header_crc;
			std::vector<uint8_t> header_copy(data, data + 56);
			header_copy.resize(64, 0);
			uint32_t calculated_crc = Crc32(header_copy.data(), 56);
			if (stored_crc != calculated_crc)
				return SetError(error, "PXWM header CRC mismatch");
			for (uint64_t bit = 0; bit < 64; ++bit)
			{
				uint64_t mask = uint64_t(1) << bit;
				if ((features_required & mask) && !IsKnownRequiredFeature(mask))
					return SetError(error, "unsupported required PXWM feature bit");
			}
			header.version_major = version_major;
			header.version_minor = version_minor;
			header.header_size = header_size;
			header.flags = flags;
			header.file_size = file_size;
			header.chunk_dir_offset = dir_offset;
			header.chunk_count = chunk_count;
			header.chunk_dir_entry_size = entry_size;
			header.features_required = features_required;
			header.features_optional = features_optional;
			header.header_crc32 = stored_crc;
			return true;
		}

		void WriteHeader(ByteWriter &w, const Header &header)
		{
			w.Bytes(kMagic, 4);
			w.U16(header.version_major);
			w.U16(header.version_minor);
			w.U32(header.header_size);
			w.U32(header.flags);
			w.U64(header.file_size);
			w.U64(header.chunk_dir_offset);
			w.U32(header.chunk_count);
			w.U16(header.chunk_dir_entry_size);
			w.U16(0);
			w.U64(header.features_required);
			w.U64(header.features_optional);
			w.U32(header.header_crc32);
			w.U32(0);
		}

		bool ReadChunkInfo(ByteReader &r, ChunkInfo &info, std::string &error)
		{
			uint32_t type = 0, reserved = 0, crc = 0;
			uint16_t flags = 0;
			uint8_t vmaj = 0, vmin = 0;
			uint64_t cell_id = 0, offset = 0, stored = 0, uncompressed = 0;
			if (!r.U32(type) || !r.U16(flags) || !r.U8(vmaj) || !r.U8(vmin)
				|| !r.U64(cell_id) || !r.U64(offset) || !r.U64(stored)
				|| !r.U64(uncompressed) || !r.U32(crc) || !r.U32(reserved))
				return SetError(error, "truncated PXWM chunk directory entry");
			if (reserved != 0)
				return SetError(error, "non-zero reserved chunk directory field");
			if ((flags & 0xC000u) != 0)
				return SetError(error, "reserved chunk flags set");
			if ((flags & kChunkCodecMask) != 0 && ((flags & kChunkCodecMask) >> kChunkCodecShift) != uint32_t(kChunkCodecLz4))
				return SetError(error, "unsupported chunk codec");
			info.type = type;
			info.flags = flags;
			info.version_major = vmaj;
			info.version_minor = vmin;
			info.cell_id = cell_id;
			info.offset = offset;
			info.stored_size = stored;
			info.uncompressed_size = uncompressed;
			info.payload_crc32 = crc;
			return true;
		}

		void WriteChunkInfo(ByteWriter &w, const ChunkInfo &info)
		{
			w.U32(info.type);
			w.U16(info.flags);
			w.U8(info.version_major);
			w.U8(info.version_minor);
			w.U64(info.cell_id);
			w.U64(info.offset);
			w.U64(info.stored_size);
			w.U64(info.uncompressed_size);
			w.U32(info.payload_crc32);
			w.U32(0);
		}

		bool ValidateString(const std::string &s, std::string &error)
		{
			if (s.size() > 1024 * 1024)
				return SetError(error, "string exceeds PXWM length limit");
			for (unsigned char c : s)
			{
				if (c == 0)
					return SetError(error, "string contains NUL byte");
			}
			return true;
		}

		bool CheckStringRef(const std::vector<std::string> &strings, uint32_t ref, std::string &out, std::string &error)
		{
			if (ref >= strings.size())
				return SetError(error, "string reference out of range");
			out = strings[ref];
			return true;
		}

		struct OutChunk
		{
			uint32_t type = 0;
			uint16_t flags = 0;
			uint8_t version_major = 1;
			uint8_t version_minor = 0;
			uint64_t cell_id = kGlobalCellId;
			std::vector<uint8_t> payload;
		};

		bool ParseCellChunk(const std::vector<uint8_t> &payload, std::vector<Cell> &cells, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count == 0)
				return SetError(error, "missing/empty CELLS chunk");
			for (uint32_t i = 0; i < count; ++i)
			{
				uint64_t id = 0, tmp = 0;
				int64_t origin[3] = {};
				float lmin[3] = {}, lmax[3] = {};
				uint32_t flags = 0, neighbor_count = 0;
				if (!r.U64(id))
					return SetError(error, "truncated CELLS chunk");
				for (int a = 0; a < 3; ++a) { if (!r.U64(tmp)) return SetError(error, "truncated CELLS chunk"); origin[a] = int64_t(tmp); }
				for (int a = 0; a < 3; ++a) if (!r.F32(lmin[a])) return SetError(error, "truncated CELLS chunk");
				for (int a = 0; a < 3; ++a) if (!r.F32(lmax[a])) return SetError(error, "truncated CELLS chunk");
				if (!r.U32(flags) || !r.U32(neighbor_count))
					return SetError(error, "truncated CELLS chunk");
				if (id == 0 || id == kGlobalCellId)
					return SetError(error, "invalid cell id");
				if (neighbor_count > 1024)
					return SetError(error, "cell neighbor count exceeds limit");
				Cell c;
				c.id = id;
				c.flags = flags;
				for (int a = 0; a < 3; ++a)
				{
					c.origin[a] = origin[a];
					c.local_min[a] = lmin[a];
					c.local_max[a] = lmax[a];
				}
				if (!IsFinite3f(c.local_min) || !IsFinite3f(c.local_max)
					|| c.local_min[0] > c.local_max[0] || c.local_min[1] > c.local_max[1] || c.local_min[2] > c.local_max[2])
					return SetError(error, "invalid cell bounds");
				for (uint32_t n = 0; n < neighbor_count; ++n)
				{
					uint64_t nb = 0;
					if (!r.U64(nb)) return SetError(error, "truncated CELLS neighbor list");
					c.neighbors.push_back(nb);
				}
				cells.push_back(c);
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in CELLS chunk");
			return true;
		}

		bool ParseGeometryChunk(const std::vector<uint8_t> &payload, uint64_t cell_id, std::vector<Mesh> &meshes, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count))
				return SetError(error, "truncated GEOM chunk");
			for (uint32_t m = 0; m < count; ++m)
			{
				Mesh mesh;
				mesh.cell_id = cell_id;
				uint64_t owner = 0;
				uint32_t vertex_count = 0, index_count = 0, submesh_count = 0;
				if (!r.U64(owner) || !r.U32(vertex_count))
					return SetError(error, "truncated GEOM mesh header");
				mesh.owner_id = owner;
				if (vertex_count > 16u * 1024u * 1024u || vertex_count > r.Remaining() / 32)
					return SetError(error, "GEOM vertex count exceeds limit/payload");
				mesh.vertices.resize(vertex_count);
				for (uint32_t v = 0; v < vertex_count; ++v)
				{
					for (int a = 0; a < 3; ++a) if (!r.F32(mesh.vertices[v].position[a])) return SetError(error, "truncated GEOM vertex");
					for (int a = 0; a < 3; ++a) if (!r.F32(mesh.vertices[v].normal[a])) return SetError(error, "truncated GEOM vertex");
					for (int a = 0; a < 2; ++a) if (!r.F32(mesh.vertices[v].uv[a])) return SetError(error, "truncated GEOM vertex");
					Vertex &vt = mesh.vertices[v];
					if (!IsFinite3f(vt.position) || !IsFinite3f(vt.normal) || !IsFinite(vt.uv[0]) || !IsFinite(vt.uv[1]))
						return SetError(error, "non-finite GEOM vertex data");
				}
				if (!r.U32(index_count) || index_count > 64u * 1024u * 1024u || index_count > r.Remaining() / 4)
					return SetError(error, "invalid GEOM index count/payload");
				mesh.indices.resize(index_count);
				for (uint32_t i = 0; i < index_count; ++i)
					if (!r.U32(mesh.indices[i])) return SetError(error, "truncated GEOM index data");
				if (!r.U32(submesh_count))
					return SetError(error, "truncated GEOM submesh count");
				if (submesh_count > 65536 || submesh_count > r.Remaining() / 36)
					return SetError(error, "GEOM submesh count exceeds limit/payload");
				mesh.submeshes.resize(submesh_count);
				for (uint32_t s = 0; s < submesh_count; ++s)
				{
					Submesh &sm = mesh.submeshes[s];
					if (!r.U32(sm.material_id) || !r.U32(sm.first_index) || !r.U32(sm.index_count))
						return SetError(error, "truncated GEOM submesh");
					for (int a = 0; a < 3; ++a) if (!r.F32(sm.bounds_min[a])) return SetError(error, "truncated GEOM submesh bounds");
					for (int a = 0; a < 3; ++a) if (!r.F32(sm.bounds_max[a])) return SetError(error, "truncated GEOM submesh bounds");
					if (!IsFinite3f(sm.bounds_min) || !IsFinite3f(sm.bounds_max)
						|| sm.bounds_min[0] > sm.bounds_max[0] || sm.bounds_min[1] > sm.bounds_max[1] || sm.bounds_min[2] > sm.bounds_max[2])
						return SetError(error, "invalid GEOM submesh bounds");
				}
				meshes.push_back(mesh);
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in GEOM chunk");
			return true;
		}

		bool ParseCollisionChunk(const std::vector<uint8_t> &payload, uint64_t cell_id, std::vector<CollisionShape> &shapes, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count))
				return SetError(error, "truncated COLL chunk");
			for (uint32_t s = 0; s < count; ++s)
			{
				CollisionShape shape;
				shape.cell_id = cell_id;
				uint32_t kind = 0, content = 0, material = 0, vertex_count = 0, index_count = 0, plane_count = 0;
				uint64_t owner = 0;
				if (!r.U32(kind) || !r.U32(content) || !r.U32(material) || !r.U64(owner)
					|| !r.U32(vertex_count) || !r.U32(index_count) || !r.U32(plane_count))
					return SetError(error, "truncated COLL shape header");
				if (kind != kCollisionConvexHull && kind != kCollisionTriangleMesh)
					return SetError(error, "unsupported COLL shape kind");
				if (vertex_count > 16u * 1024u * 1024u || plane_count > 1024
					|| size_t(vertex_count) * 12 > r.Remaining() || size_t(index_count) * 4 > r.Remaining()
					|| size_t(plane_count) * 16 > r.Remaining())
					return SetError(error, "COLL shape exceeds limit/payload");
				shape.kind = kind;
				shape.content_flags = content;
				shape.material_id = material;
				shape.owner_id = owner;
				shape.vertices.resize(size_t(vertex_count) * 3);
				for (float &f : shape.vertices)
					if (!r.F32(f)) return SetError(error, "truncated COLL vertices");
				for (size_t i = 0; i < shape.vertices.size(); ++i)
					if (!IsFinite(shape.vertices[i])) return SetError(error, "non-finite COLL vertex");
				shape.indices.resize(index_count);
				for (uint32_t i = 0; i < index_count; ++i)
					if (!r.U32(shape.indices[i])) return SetError(error, "truncated COLL indices");
				shape.planes.resize(size_t(plane_count) * 4);
				for (float &f : shape.planes)
					if (!r.F32(f)) return SetError(error, "truncated COLL planes");
				for (size_t i = 0; i < shape.planes.size(); ++i)
					if (!IsFinite(shape.planes[i])) return SetError(error, "non-finite COLL plane");
				shapes.push_back(shape);
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in COLL chunk");
			return true;
		}

		bool ParsePatchChunk(const std::vector<uint8_t> &payload, uint64_t cell_id, std::vector<Patch> &patches, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint64_t owner = 0;
			uint32_t kind = 0, u_count = 0, v_count = 0, material = 0, has_uv = 0;
			float tolerance = 0;
			if (!r.U64(owner) || !r.U32(kind) || !r.U32(u_count) || !r.U32(v_count)
				|| !r.U32(material) || !r.F32(tolerance) || !r.U32(has_uv))
				return SetError(error, "truncated PATC header");
			if (kind != 1)
				return SetError(error, "unsupported PATC kind");
			if (u_count < 2 || v_count < 2 || u_count > kMaxPatchAxis || v_count > kMaxPatchAxis)
				return SetError(error, "invalid PATC control grid dimensions");
			if (!IsFinite(tolerance) || tolerance <= 0.0f)
				return SetError(error, "invalid PATC tessellation tolerance");
			if (has_uv > 1)
				return SetError(error, "invalid PATC UV flag");
			const size_t count = size_t(u_count) * size_t(v_count);
			if (count > 4096)
				return SetError(error, "PATC control point count exceeds limit");
			Patch patch;
			patch.cell_id = cell_id;
			patch.owner_id = owner;
			patch.kind = kind;
			patch.u_count = u_count;
			patch.v_count = v_count;
			patch.material_id = material;
			patch.tolerance = tolerance;
			patch.has_control_uvs = has_uv != 0;
			patch.control_points.resize(count * 3);
			for (double &v : patch.control_points)
				if (!r.F64(v)) return SetError(error, "truncated PATC control points");
			for (double v : patch.control_points)
				if (!IsFinite(v)) return SetError(error, "non-finite PATC control point");
			if (patch.has_control_uvs)
			{
				patch.control_uvs.resize(count * 2);
				for (float &v : patch.control_uvs)
					if (!r.F32(v)) return SetError(error, "truncated PATC control UVs");
				for (float v : patch.control_uvs)
					if (!IsFinite(v)) return SetError(error, "non-finite PATC control UV");
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in PATC chunk");
			patches.push_back(patch);
			return true;
		}

		bool ParseLightsChunk(const std::vector<uint8_t> &payload, uint64_t cell_id, std::vector<Light> &lights, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > r.Remaining() / 60)
				return SetError(error, "invalid/truncated WLGT chunk count");
			for (uint32_t i = 0; i < count; ++i)
			{
				Light l;
				l.cell_id = cell_id;
				if (!r.U64(l.id) || !r.U32(l.type) || !r.U32(l.flags))
					return SetError(error, "truncated WLGT header");
				for (int a = 0; a < 3; ++a) if (!r.F64(l.origin[a])) return SetError(error, "truncated WLGT origin");
				for (int a = 0; a < 3; ++a) if (!r.F32(l.color[a])) return SetError(error, "truncated WLGT color");
				if (!r.F32(l.intensity) || !r.F32(l.radius))
					return SetError(error, "truncated WLGT parameters");
				if (!IsFinite3(l.origin) || !IsFinite3f(l.color) || !IsFinite(l.intensity) || !IsFinite(l.radius)
					|| l.intensity < 0.0f || l.radius < 0.0f)
					return SetError(error, "invalid WLGT values");
				lights.push_back(l);
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in WLGT chunk");
			return true;
		}

		bool ParseVisibilityChunk(const std::vector<uint8_t> &payload, std::vector<CellVisibility> &visibility, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count == 0 || count > 65536 || count > r.Remaining() / 12)
				return SetError(error, "invalid/truncated VISI chunk count");
			for (uint32_t i = 0; i < count; ++i)
			{
				CellVisibility cv;
				uint32_t visible_count = 0;
				if (!r.U64(cv.cell_id) || !r.U32(visible_count))
					return SetError(error, "truncated VISI entry");
				if (cv.cell_id == 0 || cv.cell_id == kGlobalCellId)
					return SetError(error, "invalid VISI cell id");
				if (visible_count > 65536 || visible_count > r.Remaining() / 8)
					return SetError(error, "invalid VISI visible cell count");
				cv.visible_cells.resize(visible_count);
				for (uint32_t n = 0; n < visible_count; ++n)
					if (!r.U64(cv.visible_cells[n])) return SetError(error, "truncated VISI visible list");
				visibility.push_back(std::move(cv));
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in VISI chunk");
			return true;
		}

		bool ParseCubemapsChunk(const std::vector<uint8_t> &payload, std::vector<Cubemap> &cubemaps, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > 4096 || count > r.Remaining() / 16)
				return SetError(error, "invalid/truncated CUBE chunk count");
			for (uint32_t i = 0; i < count; ++i)
			{
				Cubemap c;
				for (int a = 0; a < 3; ++a)
				{
					uint32_t v = 0;
					if (!r.U32(v)) return SetError(error, "truncated CUBE origin");
					c.origin[a] = int32_t(v);
				}
				if (!r.U32(c.size)) return SetError(error, "truncated CUBE size");
				if (c.size > 2048)
					return SetError(error, "CUBE size exceeds limit");
				cubemaps.push_back(c);
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in CUBE chunk");
			return true;
		}

		bool ValidateClipHulls(const ClipHulls &hulls, std::string &error)
		{
			if (hulls.models.empty())
				return true;
			if (hulls.planes.empty())
				return SetError(error, "HULL chunk has no planes");
			for (const ClipPlane &p : hulls.planes)
			{
				if (!std::isfinite(p.normal[0]) || !std::isfinite(p.normal[1])
					|| !std::isfinite(p.normal[2]) || !std::isfinite(p.dist))
					return SetError(error, "non-finite HULL plane");
			}
			// children always follow their parent, so trees can not contain cycles
			const auto childValid = [&hulls](int32_t child, int64_t parent)
			{
				return child < 0 ? child >= -32768 : (child > parent && size_t(child) < hulls.nodes.size());
			};
			for (size_t i = 0; i < hulls.nodes.size(); ++i)
			{
				const ClipNode &n = hulls.nodes[i];
				if (n.plane < 0 || size_t(n.plane) >= hulls.planes.size()
					|| !childValid(n.children[0], int64_t(i)) || !childValid(n.children[1], int64_t(i)))
					return SetError(error, "HULL node reference out of range");
			}
			for (const ClipModel &m : hulls.models)
			{
				for (int a = 0; a < 3; ++a)
				{
					if (!std::isfinite(m.mins[a]) || !std::isfinite(m.maxs[a]) || m.mins[a] > m.maxs[a])
						return SetError(error, "invalid HULL model bounds");
				}
				for (int32_t head : m.headnode)
				{
					if (!childValid(head, -1))
						return SetError(error, "HULL head node out of range");
				}
			}
			return true;
		}

		bool ParseClipHullsChunk(const std::vector<uint8_t> &payload, ClipHulls &hulls, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t planes = 0, nodes = 0, models = 0, v = 0;
			if (!hulls.models.empty())
				return SetError(error, "duplicate HULL chunk");
			if (!r.U32(planes) || !r.U32(nodes) || !r.U32(models))
				return SetError(error, "truncated HULL chunk");
			if (uint64_t(planes) * 20u + uint64_t(nodes) * 12u + uint64_t(models) * 44u != r.Remaining())
				return SetError(error, "invalid HULL chunk size");
			hulls.planes.resize(planes);
			hulls.nodes.resize(nodes);
			hulls.models.resize(models);
			for (ClipPlane &p : hulls.planes)
			{
				for (float &f : p.normal) r.F32(f);
				r.F32(p.dist);
				r.U32(v); p.type = int32_t(v);
			}
			for (ClipNode &n : hulls.nodes)
			{
				r.U32(v); n.plane = int32_t(v);
				for (int32_t &child : n.children) { r.U32(v); child = int32_t(v); }
			}
			for (ClipModel &m : hulls.models)
			{
				for (float &f : m.mins) r.F32(f);
				for (float &f : m.maxs) r.F32(f);
				for (int32_t &head : m.headnode) { r.U32(v); head = int32_t(v); }
				r.U32(m.flags);
			}
			return ValidateClipHulls(hulls, error);
		}

		bool ParseAssetsChunk(const std::vector<uint8_t> &payload, std::vector<Asset> &assets,
			const std::vector<std::string> &strings, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > 65536 || count > r.Remaining() / 20)
				return SetError(error, "invalid/truncated ASET chunk count");
			assets.reserve(assets.size() + count);
			for (uint32_t i = 0; i < count; ++i)
			{
				Asset a;
				uint32_t path_ref = 0, flags = 0;
				if (!r.U32(path_ref) || !r.U32(flags) || !r.U32(a.crc32) || !r.U64(a.expected_size))
					return SetError(error, "truncated ASET record");
				if (!CheckStringRef(strings, path_ref, a.path, error))
					return false;
				if (a.path.empty())
					return SetError(error, "empty ASET asset path");
				a.flags = flags;
				assets.push_back(std::move(a));
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in ASET chunk");
			return true;
		}

		bool ParseModelLightChunk(const std::vector<uint8_t> &payload, std::vector<ModelLight> &blocks, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > 16)
				return SetError(error, "invalid/truncated MLIT chunk count");
			for (uint32_t i = 0; i < count; ++i)
			{
				ModelLight block;
				uint32_t size = 0;
				if (!r.U32(block.format) || !r.U32(size) || size > r.Remaining())
					return SetError(error, "truncated MLIT block");
				block.data.resize(size);
				if (size && !r.Bytes(block.data.data(), size))
					return SetError(error, "truncated MLIT data");
				blocks.push_back(std::move(block));
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in MLIT chunk");
			return true;
		}

		bool ParseLightProbesChunk(const std::vector<uint8_t> &payload, uint64_t cell_id,
			std::vector<LightProbe> &probes, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > 65536 || count > r.Remaining() / 120)
				return SetError(error, "invalid/truncated LPRB chunk count");
			probes.reserve(probes.size() + count);
			for (uint32_t i = 0; i < count; ++i)
			{
				LightProbe p;
				p.cell_id = cell_id;
				for (int a = 0; a < 3; ++a)
					if (!r.F32(p.position[a])) return SetError(error, "truncated LPRB position");
				if (!IsFinite3f(p.position))
					return SetError(error, "non-finite LPRB probe position");
				for (int band = 0; band < 9; ++band)
					for (int channel = 0; channel < 3; ++channel)
					{
						if (!r.F32(p.sh[band][channel])) return SetError(error, "truncated LPRB SH coefficient");
						if (!IsFinite(p.sh[band][channel]))
							return SetError(error, "non-finite LPRB SH coefficient");
					}
				probes.push_back(p);
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in LPRB chunk");
			return true;
		}

		bool ParseLightmapsChunk(const std::vector<uint8_t> &payload, uint64_t cell_id,
			std::vector<LightmapPage> &pages, std::vector<LightmapBinding> &bindings, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t page_count = 0;
			if (!r.U32(page_count) || page_count > 256)
				return SetError(error, "invalid/truncated LMAP page count");
			for (uint32_t i = 0; i < page_count; ++i)
			{
				LightmapPage page;
				page.cell_id = cell_id;
				page.local_index = i;
				uint32_t data_size = 0;
				if (!r.U32(page.width) || !r.U32(page.height) || !r.U32(page.format) || !r.U32(data_size))
					return SetError(error, "truncated LMAP page header");
				if (page.width == 0 || page.height == 0 || page.width > 4096 || page.height > 4096)
					return SetError(error, "invalid LMAP page dimensions");
				if (page.format != kLightmapFormatLdrRgb8 && page.format != kLightmapFormatHdrRgb16f)
					return SetError(error, "unsupported LMAP page format");
				const uint64_t bytes_per_pixel = page.format == kLightmapFormatHdrRgb16f ? 6u : 3u;
				const uint64_t expected_size = uint64_t(page.width) * uint64_t(page.height) * bytes_per_pixel;
				if (expected_size > 64u * 1024u * 1024u || uint64_t(data_size) != expected_size)
					return SetError(error, "invalid LMAP page data size");
				if (r.Remaining() < data_size)
					return SetError(error, "truncated LMAP page data");
				page.data.resize(data_size);
				if (!r.Bytes(page.data.data(), data_size))
					return SetError(error, "truncated LMAP page payload");
				if (page.format == kLightmapFormatHdrRgb16f)
				{
					for (size_t i = 0; i + 1 < page.data.size(); i += 2)
					{
						const uint16_t half = uint16_t(page.data[i] | (uint16_t(page.data[i + 1]) << 8));
						if (!IsValidLightmapHalf(half))
							return SetError(error, "invalid LMAP HDR half-float value");
					}
				}
				pages.push_back(std::move(page));
			}
			uint32_t binding_count = 0;
			if (!r.U32(binding_count) || binding_count > 1024)
				return SetError(error, "invalid/truncated LMAP binding count");
			for (uint32_t i = 0; i < binding_count; ++i)
			{
				LightmapBinding b;
				b.cell_id = cell_id;
				if (!r.U32(b.material_id) || !r.U64(b.owner_id) || !r.U32(b.page_index)
					|| !r.F32(b.uv_min[0]) || !r.F32(b.uv_min[1])
					|| !r.F32(b.uv_max[0]) || !r.F32(b.uv_max[1]))
					return SetError(error, "truncated LMAP binding");
				bindings.push_back(b);
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in LMAP chunk");
			return true;
		}

		bool ReadStyles(ByteReader &r, uint8_t version, uint16_t (&styles)[4])
		{
			for (uint16_t &style : styles)
			{
				uint8_t narrow = 0;
				if (version >= 2 ? !r.U16(style) : !r.U8(narrow))
					return false;
				if (version < 2)
					style = narrow;
			}
			return true;
		}

		// One record per mesh of the cell, in GEOM order. Runs after all GEOM chunks.
		// Version 1 stores the styles as bytes, version 2 as 16-bit numbers.
		constexpr uint8_t kBakedLightingWideStyles = 2;

		bool ParseBakedLightingChunk(const std::vector<uint8_t> &payload, uint8_t version, uint64_t cell_id,
			std::vector<Mesh> &meshes, std::string &error)
		{
			std::vector<Mesh *> cell_meshes;
			for (Mesh &mesh : meshes)
				if (mesh.cell_id == cell_id) cell_meshes.push_back(&mesh);
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count != cell_meshes.size())
				return SetError(error, "LMUV mesh count does not match GEOM");
			for (Mesh *mesh : cell_meshes)
			{
				BakedLighting &b = mesh->baked;
				uint32_t present = 0, uv_count = 0;
				if (!r.U32(present) || !r.U32(b.page) || !r.U32(b.deluxe_page) || !r.U32(b.hdr_page)
					|| !ReadStyles(r, version, b.styles) || !r.U32(uv_count))
					return SetError(error, "truncated LMUV record");
				for (uint16_t style : b.styles)
					if (style >= kMaxLightStyles) return SetError(error, "invalid LMUV light style");
				b.present = present != 0;
				if ((uv_count != 0 && uv_count != mesh->vertices.size()) || uv_count > r.Remaining() / 32)
					return SetError(error, "invalid LMUV vertex count");
				b.uvs.resize(size_t(uv_count) * 8);
				for (float &f : b.uvs)
					if (!r.F32(f)) return SetError(error, "truncated LMUV coordinates");
			}
			if (!r.AtEnd())
				return SetError(error, "trailing bytes in LMUV chunk");
			return true;
		}

		bool ParseAmbientProbesChunk(const std::vector<uint8_t> &payload, World &world, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t groups = 0, probes = 0;
			if (!r.U32(groups) || !r.U32(probes)
				|| uint64_t(groups) * 32 + uint64_t(probes) * 30 != r.Remaining())
				return SetError(error, "invalid AMBP chunk size");
			world.ambient_groups.resize(groups);
			world.ambient_probes.resize(probes);
			for (AmbientGroup &g : world.ambient_groups)
			{
				for (float &f : g.mins) r.F32(f);
				for (float &f : g.maxs) r.F32(f);
				r.U32(g.first_probe);
				r.U32(g.probe_count);
			}
			for (AmbientProbe &p : world.ambient_probes)
			{
				for (float &f : p.origin) r.F32(f);
				r.Bytes(&p.color[0][0], 18);
			}
			return true;
		}

		bool ParseLightSourcesChunk(const std::vector<uint8_t> &payload, std::vector<LightSource> &lights, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || uint64_t(count) * 68 != r.Remaining())
				return SetError(error, "invalid LSRC chunk size");
			lights.resize(count);
			for (LightSource &l : lights)
			{
				uint32_t submodel = 0;
				r.U32(l.emit_type); r.U32(l.style); r.U32(l.falloff); r.U32(submodel);
				l.submodel = int32_t(submodel);
				for (float &f : l.origin) r.F32(f);
				for (float &f : l.intensity) r.F32(f);
				for (float &f : l.normal) r.F32(f);
				r.F32(l.stopdot); r.F32(l.stopdot2); r.F32(l.fade); r.F32(l.radius);
			}
			return true;
		}

		bool ParseTexturesChunk(const std::vector<uint8_t> &payload, std::vector<EmbeddedTexture> &textures,
			const std::vector<std::string> &strings, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			EmbeddedTexture tex;
			uint32_t name_ref = 0, size = 0;
			if (!r.U32(name_ref) || !r.U32(size) || size != r.Remaining())
				return SetError(error, "invalid MTEX chunk size");
			if (!CheckStringRef(strings, name_ref, tex.name, error))
				return false;
			tex.miptex.resize(size);
			if (size) r.Bytes(tex.miptex.data(), size);
			textures.push_back(std::move(tex));
			return true;
		}

		bool ValidateSurfaceFaces(const World &world, std::string &error)
		{
			const SurfaceFaces &s = world.surface_faces;
			if (s.vertices.size() % 3 != 0)
				return SetError(error, "invalid FACE vertex array");
			for (const SurfaceTexture &t : s.textures)
				if (t.name.empty() || t.name.size() > 63)
					return SetError(error, "invalid FACE texture name");
			uint32_t last_node = 0;
			for (const SurfaceFace &f : s.faces)
			{
				if (f.node >= world.clip_hulls.nodes.size() || f.node < last_node || f.texture >= s.textures.size()
					|| f.vertex_count < 3 || uint64_t(f.first_vertex) + f.vertex_count > s.vertices.size() / 3)
					return SetError(error, "invalid FACE reference");
				last_node = f.node;
			}
			for (float v : s.vertices)
				if (!IsFinite(v)) return SetError(error, "non-finite FACE vertex");
			return true;
		}

		bool ParseSurfaceFacesChunk(const std::vector<uint8_t> &payload, SurfaceFaces &out, std::string &error)
		{
			ByteReader r(payload.data(), payload.size());
			uint32_t textures = 0, faces = 0, vertices = 0;
			if (!out.textures.empty() || !out.faces.empty())
				return SetError(error, "duplicate FACE chunk");
			if (!r.U32(textures) || !r.U32(faces) || !r.U32(vertices)
				|| uint64_t(textures) * 72u + uint64_t(faces) * 16u + uint64_t(vertices) * 12u != r.Remaining())
				return SetError(error, "invalid FACE chunk size");
			out.textures.resize(textures);
			out.faces.resize(faces);
			out.vertices.resize(size_t(vertices) * 3);
			for (SurfaceTexture &t : out.textures)
			{
				char name[64];
				r.Bytes(name, sizeof(name));
				name[63] = 0;
				t.name = name;
				r.U32(t.width); r.U32(t.height);
			}
			for (SurfaceFace &f : out.faces)
			{
				r.U32(f.node); r.U32(f.texture); r.U32(f.first_vertex); r.U32(f.vertex_count);
			}
			for (float &v : out.vertices) r.F32(v);
			return true;
		}

		bool ValidateBakedData(const World &world, std::string &error)
		{
			std::unordered_map<uint64_t, uint32_t> page_count;
			for (const LightmapPage &page : world.lightmap_pages)
				page_count[page.cell_id]++;
			for (const Mesh &mesh : world.meshes)
			{
				const BakedLighting &b = mesh.baked;
				if (!b.present)
					continue;
				auto it = page_count.find(mesh.cell_id);
				const uint32_t pages = it != page_count.end() ? it->second : 0;
				for (uint32_t page : { b.page, b.deluxe_page, b.hdr_page })
					if (page != kNoLightmapPage && page >= pages)
						return SetError(error, "baked lighting references unknown lightmap page");
				if (b.uvs.size() != (b.page != kNoLightmapPage ? mesh.vertices.size() * 8 : 0))
					return SetError(error, "baked lighting UV count does not match the mesh");
				for (float f : b.uvs)
					if (!IsFinite(f)) return SetError(error, "non-finite baked lighting UV");
			}
			for (const AmbientGroup &g : world.ambient_groups)
				if (!IsFinite3f(g.mins) || !IsFinite3f(g.maxs)
					|| uint64_t(g.first_probe) + g.probe_count > world.ambient_probes.size())
					return SetError(error, "invalid ambient probe group");
			for (const AmbientProbe &p : world.ambient_probes)
				if (!IsFinite3f(p.origin)) return SetError(error, "non-finite ambient probe origin");
			for (const LightSource &l : world.light_sources)
				if (l.emit_type > 3 || l.style >= kMaxLightStyles || !IsFinite3f(l.origin) || !IsFinite3f(l.intensity) || !IsFinite3f(l.normal)
					|| !IsFinite(l.stopdot) || !IsFinite(l.stopdot2) || !IsFinite(l.fade) || !IsFinite(l.radius))
					return SetError(error, "invalid light source");
			for (const EmbeddedTexture &t : world.textures)
				if (t.name.empty() || t.miptex.size() < 40)
					return SetError(error, "invalid embedded texture");
			return ValidateSurfaceFaces(world, error);
		}

		bool FindCell(const std::vector<Cell> &cells, uint64_t id, const Cell **out)
		{
			if (id == kGlobalCellId)
			{
				*out = nullptr;
				return true;
			}
			for (const Cell &c : cells)
			{
				if (c.id == id)
				{
					*out = &c;
					return true;
				}
			}
			return false;
		}

		bool WithinCellBounds(const Cell &cell, const float pos[3], double epsilon)
		{
			for (int a = 0; a < 3; ++a)
			{
				const double p = double(pos[a]);
				if (p < double(cell.local_min[a]) - epsilon || p > double(cell.local_max[a]) + epsilon)
					return false;
			}
			return true;
		}

		bool ValidateMeshBounds(const Mesh &mesh, const Cell *cell, std::string &error)
		{
			if (mesh.vertices.empty())
				return SetError(error, "mesh has no vertices");
			if (mesh.indices.size() % 3 != 0)
				return SetError(error, "mesh index count is not a multiple of three");
			for (uint32_t idx : mesh.indices)
				if (idx >= mesh.vertices.size())
					return SetError(error, "mesh index out of range");
			if (mesh.submeshes.empty())
				return SetError(error, "mesh has no submeshes");
			uint64_t material_mask = 0;
			(void)material_mask;
			for (const Submesh &sm : mesh.submeshes)
			{
				if (sm.index_count == 0 || (sm.first_index + sm.index_count) > mesh.indices.size())
					return SetError(error, "submesh index range out of bounds");
				if (sm.index_count % 3 != 0)
					return SetError(error, "submesh index count is not a multiple of three");
				if (!IsFinite3f(sm.bounds_min) || !IsFinite3f(sm.bounds_max))
					return SetError(error, "non-finite submesh bounds");
			}
			if (cell && mesh.owner_id == 0)
			{
				for (const Vertex &v : mesh.vertices)
					if (!WithinCellBounds(*cell, v.position, kBoundsEpsilon))
						return SetError(error, "cell-local mesh vertex outside cell bounds");
			}
			return true;
		}

		bool BuildStringLookup(const World &world, std::unordered_map<std::string, uint32_t> &lookup, std::string &error)
		{
			for (uint32_t i = 0; i < world.strings.size(); ++i)
			{
				if (!ValidateString(world.strings[i], error)) return false;
				lookup[world.strings[i]] = i;
			}
			return true;
		}

		uint32_t StringRef(const std::unordered_map<std::string, uint32_t> &lookup, const std::string &s)
		{
			auto it = lookup.find(s);
			return it == lookup.end() ? 0u : it->second;
		}

		bool WriteGeometryChunk(const std::vector<const Mesh *> &group, std::vector<uint8_t> &payload, std::string &error)
		{
			ByteWriter w;
			w.U32(uint32_t(group.size()));
			for (const Mesh *mesh : group)
			{
				if (!mesh) return SetError(error, "null mesh");
				w.U64(mesh->owner_id);
				w.U32(uint32_t(mesh->vertices.size()));
				for (const Vertex &v : mesh->vertices)
				{
					for (float f : v.position) w.F32(f);
					for (float f : v.normal) w.F32(f);
					for (float f : v.uv) w.F32(f);
				}
				w.U32(uint32_t(mesh->indices.size()));
				for (uint32_t i : mesh->indices) w.U32(i);
				w.U32(uint32_t(mesh->submeshes.size()));
				for (const Submesh &sm : mesh->submeshes)
				{
					w.U32(sm.material_id);
					w.U32(sm.first_index);
					w.U32(sm.index_count);
					for (float f : sm.bounds_min) w.F32(f);
					for (float f : sm.bounds_max) w.F32(f);
				}
			}
			payload = std::move(w.data);
			return true;
		}

		bool WriteCollisionChunk(const std::vector<const CollisionShape *> &group, std::vector<uint8_t> &payload, std::string &error)
		{
			ByteWriter w;
			w.U32(uint32_t(group.size()));
			for (const CollisionShape *shape : group)
			{
				if (!shape) return SetError(error, "null collision shape");
				w.U32(shape->kind);
				w.U32(shape->content_flags);
				w.U32(shape->material_id);
				w.U64(shape->owner_id);
				w.U32(uint32_t(shape->vertices.size() / 3));
				w.U32(uint32_t(shape->indices.size()));
				w.U32(uint32_t(shape->planes.size() / 4));
				for (float f : shape->vertices) w.F32(f);
				for (uint32_t i : shape->indices) w.U32(i);
				for (float f : shape->planes) w.F32(f);
			}
			payload = std::move(w.data);
			return true;
		}

		bool WritePatchPayload(const Patch &patch, std::vector<uint8_t> &payload, std::string &error)
		{
			if (patch.kind != 1 || patch.u_count < 2 || patch.v_count < 2
				|| patch.u_count > kMaxPatchAxis || patch.v_count > kMaxPatchAxis)
				return SetError(error, "invalid patch dimensions/kind");
			const size_t count = size_t(patch.u_count) * size_t(patch.v_count);
			if (patch.control_points.size() != count * 3
				|| (patch.has_control_uvs && patch.control_uvs.size() != count * 2))
				return SetError(error, "patch control array size mismatch");
			ByteWriter w;
			w.U64(patch.owner_id);
			w.U32(patch.kind);
			w.U32(patch.u_count);
			w.U32(patch.v_count);
			w.U32(patch.material_id);
			w.F32(patch.tolerance);
			w.U32(patch.has_control_uvs ? 1u : 0u);
			for (double d : patch.control_points) w.F64(d);
			if (patch.has_control_uvs)
				for (float f : patch.control_uvs) w.F32(f);
			payload = std::move(w.data);
			return true;
		}

		bool WriteLightsPayload(const std::vector<const Light *> &group, std::vector<uint8_t> &payload)
		{
			ByteWriter w;
			w.U32(uint32_t(group.size()));
			for (const Light *light : group)
			{
				w.U64(light->id);
				w.U32(light->type);
				w.U32(light->flags);
				for (double d : light->origin) w.F64(d);
				for (float f : light->color) w.F32(f);
				w.F32(light->intensity);
				w.F32(light->radius);
			}
			payload = std::move(w.data);
			return true;
		}
	}

	bool IsKnownRequiredFeature(uint64_t bit)
	{
		return bit != 0 && (bit & ~uint64_t(0x1FFu)) == 0;
	}

	bool IsKnownChunkType(uint32_t type)
	{
		switch (type)
		{
		case kChunkInfo:
		case kChunkStrings:
		case kChunkMaterials:
		case kChunkEntities:
		case kChunkCells:
		case kChunkGeometry:
		case kChunkCollision:
		case kChunkLightmaps:
		case kChunkWorldLights:
		case kChunkLightProbes:
		case kChunkVisibility:
		case kChunkPatches:
		case kChunkAssets:
		case kChunkCubemaps:
		case kChunkClipHulls:
		case kChunkBakedLighting:
		case kChunkAmbientProbes:
		case kChunkTextures:
		case kChunkLightSources:
		case kChunkSurfaceFaces:
		case kChunkModelLight:
			return true;
		default:
			return false;
		}
	}

	Format DetectFormat(const uint8_t *data, size_t size)
	{
		if (!data || size < 4)
			return Format::Unknown;
		if (std::memcmp(data, kMagic, 4) == 0)
			return Format::Pxwm;
		uint32_t v = uint32_t(data[0]) | (uint32_t(data[1]) << 8) | (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
		if (v == 29) return Format::Bsp29;
		if (v == 30) return Format::Bsp30;
		if (v == FourCC('B', 'S', 'P', '2')) return Format::Bsp2;
		return Format::Unknown;
	}

	bool CellGrid::IndexForPoint(const double world[3], int32_t out[3]) const
	{
		if (!ValidateCellSize(cell_size) || !IsFinite3(world))
			return false;
		for (int a = 0; a < 3; ++a)
		{
			double v = std::floor((world[a] - double(origin[a])) / double(cell_size));
			if (v < double(std::numeric_limits<int32_t>::min()) || v > double(std::numeric_limits<int32_t>::max()))
				return false;
			out[a] = int32_t(v);
		}
		return true;
	}

	bool CellGrid::IdForIndex(int32_t gx, int32_t gy, int32_t gz, uint64_t &out) const
	{
		constexpr int64_t bias = int64_t(1) << 20;
		const int64_t x = int64_t(gx) + bias;
		const int64_t y = int64_t(gy) + bias;
		const int64_t z = int64_t(gz) + bias;
		if (x < 0 || y < 0 || z < 0 || x >= (int64_t(1) << 21) || y >= (int64_t(1) << 21) || z >= (int64_t(1) << 21))
			return false;
		out = (uint64_t(x) << 42) | (uint64_t(y) << 21) | uint64_t(z);
		return out != 0 && out != kGlobalCellId;
	}

	bool CellGrid::OriginForIndex(int32_t gx, int32_t gy, int32_t gz, int64_t out[3]) const
	{
		const int64_t ix[3] = { gx, gy, gz };
		for (int a = 0; a < 3; ++a)
		{
			const int64_t delta = ix[a] * int64_t(cell_size);
			if ((ix[a] != 0 && delta / ix[a] != int64_t(cell_size))
				|| (delta > 0 && origin[a] > std::numeric_limits<int64_t>::max() - delta)
				|| (delta < 0 && origin[a] < std::numeric_limits<int64_t>::min() - delta))
				return false;
			out[a] = origin[a] + delta;
		}
		return true;
	}

	bool ValidateWorld(const World &world, std::string &error)
	{
		if (world.header.version_major != kVersionMajor)
			return SetError(error, "invalid header major version in world");
		if (!ValidateCellSize(world.info.cell_size))
			return SetError(error, "invalid cell_size (power of two 1024..32768 required)");
		if (!IsFinite3(world.info.world_min) || !IsFinite3(world.info.world_max))
			return SetError(error, "non-finite world bounds");
		for (int a = 0; a < 3; ++a)
		{
			if (world.info.world_min[a] > world.info.world_max[a])
				return SetError(error, "inverted world bounds");
			if (world.info.world_min[a] < double(-kWorldLimitV1) || world.info.world_max[a] > double(kWorldLimitV1))
				return SetError(error, "world bounds exceed V1 limit");
		}
		if (world.cells.empty())
			return SetError(error, "PXWM world has no cells");
		std::unordered_map<uint64_t, const Cell *> cell_map;
		for (const Cell &cell : world.cells)
		{
			if (cell.id == 0 || cell.id == kGlobalCellId)
				return SetError(error, "invalid cell id");
			if (!cell_map.emplace(cell.id, &cell).second)
				return SetError(error, "duplicate cell id");
			if (!IsFinite3f(cell.local_min) || !IsFinite3f(cell.local_max))
				return SetError(error, "non-finite cell bounds");
			for (int a = 0; a < 3; ++a)
			{
				if (cell.local_min[a] > cell.local_max[a])
					return SetError(error, "inverted cell bounds");
				if (cell.local_min[a] < -float(kBoundsEpsilon) || cell.local_max[a] > float(world.info.cell_size) + float(kBoundsEpsilon))
					return SetError(error, "cell local bounds outside cell_size");
			}
		}
		for (const Cell &cell : world.cells)
			for (uint64_t nb : cell.neighbors)
				if (cell_map.find(nb) == cell_map.end())
					return SetError(error, "cell neighbor reference does not exist");
		std::unordered_map<uint32_t, const Material *> material_map;
		for (const Material &mat : world.materials)
		{
			if (mat.id == 0 || !material_map.emplace(mat.id, &mat).second)
				return SetError(error, "invalid or duplicate material id");
			if (!ValidateString(mat.name, error) || !ValidateString(mat.base_texture, error))
				return false;
		}
		std::unordered_map<uint64_t, const Entity *> entity_map;
		for (const Entity &ent : world.entities)
		{
			if (ent.id == 0 || !entity_map.emplace(ent.id, &ent).second)
				return SetError(error, "invalid or duplicate entity id");
			if (!IsFinite3(ent.origin) || !IsFinite3f(ent.angles))
				return SetError(error, "non-finite entity transform");
			for (int a = 0; a < 3; ++a)
			{
				if (ent.origin[a] < -kNetworkRangeV1 || ent.origin[a] > kNetworkRangeV1)
				{
					char message[256];
					std::snprintf(message, sizeof(message),
						"entity origin outside PXWM V1 network range (+/-%.0f): id=%llu classname=%s axis=%d value=%.3f",
						kNetworkRangeV1, (unsigned long long)ent.id, ent.classname.c_str(), a, ent.origin[a]);
					return SetError(error, message);
				}
			}
			if (ent.cell_id != kGlobalCellId && cell_map.find(ent.cell_id) == cell_map.end())
				return SetError(error, "entity references unknown cell");
			if (!ValidateString(ent.classname, error))
				return false;
			for (const auto &kv : ent.keyvalues)
				if (!ValidateString(kv.first, error) || !ValidateString(kv.second, error))
					return false;
		}
		for (const Mesh &mesh : world.meshes)
		{
			const Cell *cell = nullptr;
			if (!FindCell(world.cells, mesh.cell_id, &cell))
				return SetError(error, "mesh references unknown cell");
			if (mesh.owner_id != 0 && entity_map.find(mesh.owner_id) == entity_map.end())
				return SetError(error, "mesh owner entity does not exist");
			if (!ValidateMeshBounds(mesh, cell, error))
				return false;
			for (const Vertex &v : mesh.vertices)
			{
				if (!IsFinite3f(v.position) || !IsFinite3f(v.normal) || !IsFinite(v.uv[0]) || !IsFinite(v.uv[1]))
					return SetError(error, "non-finite mesh vertex");
			}
			for (const Submesh &sm : mesh.submeshes)
			{
				if (sm.material_id != 0 && material_map.find(sm.material_id) == material_map.end())
					return SetError(error, "submesh references unknown material");
				if (sm.bounds_min[0] > sm.bounds_max[0] || sm.bounds_min[1] > sm.bounds_max[1] || sm.bounds_min[2] > sm.bounds_max[2])
					return SetError(error, "inverted submesh bounds");
			}
		}
		for (const CollisionShape &shape : world.collision_shapes)
		{
			const Cell *cell = nullptr;
			if (!FindCell(world.cells, shape.cell_id, &cell))
				return SetError(error, "collision shape references unknown cell");
			if (shape.owner_id != 0 && entity_map.find(shape.owner_id) == entity_map.end())
				return SetError(error, "collision owner entity does not exist");
			if (shape.kind != kCollisionConvexHull && shape.kind != kCollisionTriangleMesh)
				return SetError(error, "invalid collision kind");
			if (shape.vertices.empty() || shape.vertices.size() % 3 != 0)
				return SetError(error, "invalid collision vertex array");
			if (shape.kind == kCollisionTriangleMesh && (shape.indices.empty() || shape.indices.size() % 3 != 0))
				return SetError(error, "invalid collision triangle index array");
			for (float f : shape.vertices)
				if (!IsFinite(f)) return SetError(error, "non-finite collision vertex");
			for (uint32_t i : shape.indices)
				if (i >= shape.vertices.size() / 3) return SetError(error, "collision index out of range");
			if (!shape.planes.empty() && shape.planes.size() % 4 != 0)
				return SetError(error, "invalid collision plane array");
			for (float f : shape.planes)
				if (!IsFinite(f)) return SetError(error, "non-finite collision plane");
			if (shape.material_id != 0 && material_map.find(shape.material_id) == material_map.end())
				return SetError(error, "collision references unknown material");
			if (cell && shape.owner_id == 0)
			{
				for (size_t i = 0; i + 2 < shape.vertices.size(); i += 3)
				{
					const float p[3] = { shape.vertices[i], shape.vertices[i + 1], shape.vertices[i + 2] };
					if (!WithinCellBounds(*cell, p, kBoundsEpsilon))
						return SetError(error, "cell-local collision vertex outside cell bounds");
				}
			}
		}
		for (const Patch &patch : world.patches)
		{
			const Cell *cell = nullptr;
			if (!FindCell(world.cells, patch.cell_id, &cell))
				return SetError(error, "patch references unknown cell");
			if (patch.kind != 1 || patch.u_count < 2 || patch.v_count < 2
				|| patch.u_count > kMaxPatchAxis || patch.v_count > kMaxPatchAxis)
				return SetError(error, "invalid patch kind/dimensions");
			const size_t count = size_t(patch.u_count) * size_t(patch.v_count);
			if (patch.control_points.size() != count * 3)
				return SetError(error, "patch control point count mismatch");
			if (patch.has_control_uvs && patch.control_uvs.size() != count * 2)
				return SetError(error, "patch control UV count mismatch");
			if (!IsFinite(double(patch.tolerance)) || patch.tolerance <= 0.0f)
				return SetError(error, "invalid patch tolerance");
			for (double d : patch.control_points)
				if (!IsFinite(d)) return SetError(error, "non-finite patch control point");
			for (float f : patch.control_uvs)
				if (!IsFinite(f)) return SetError(error, "non-finite patch control UV");
			if (patch.material_id != 0 && material_map.find(patch.material_id) == material_map.end())
				return SetError(error, "patch references unknown material");
			if (patch.owner_id != 0 && entity_map.find(patch.owner_id) == entity_map.end())
				return SetError(error, "patch owner entity does not exist");
		}
		for (const Light &light : world.lights)
		{
			if (light.id == 0)
				return SetError(error, "invalid light id");
			const Cell *cell = nullptr;
			if (!FindCell(world.cells, light.cell_id, &cell))
				return SetError(error, "light references unknown cell");
			if (!IsFinite3(light.origin) || !IsFinite3f(light.color) || !IsFinite(light.intensity) || !IsFinite(light.radius)
				|| light.intensity < 0 || light.radius < 0)
				return SetError(error, "invalid light values");
		}
		for (const LightProbe &probe : world.light_probes)
		{
			const Cell *cell = nullptr;
			if (!FindCell(world.cells, probe.cell_id, &cell))
				return SetError(error, "light probe references unknown cell");
			if (!IsFinite3f(probe.position))
				return SetError(error, "non-finite light probe position");
			if (cell && !WithinCellBounds(*cell, probe.position, kBoundsEpsilon))
				return SetError(error, "light probe position outside cell bounds");
			for (int band = 0; band < 9; ++band)
				for (int channel = 0; channel < 3; ++channel)
					if (!IsFinite(probe.sh[band][channel]))
						return SetError(error, "non-finite light probe SH coefficient");
		}
		for (const LightmapPage &page : world.lightmap_pages)
		{
			if (page.width == 0 || page.height == 0 || page.width > 4096 || page.height > 4096)
				return SetError(error, "invalid lightmap page dimensions");
			if (page.format != kLightmapFormatLdrRgb8 && page.format != kLightmapFormatHdrRgb16f)
				return SetError(error, "unsupported lightmap page format");
			const size_t bytes_per_pixel = page.format == kLightmapFormatHdrRgb16f ? 6u : 3u;
			if (page.data.size() != size_t(page.width) * size_t(page.height) * bytes_per_pixel)
				return SetError(error, "invalid lightmap page data size");
			if (page.format == kLightmapFormatHdrRgb16f)
			{
				for (size_t i = 0; i + 1 < page.data.size(); i += 2)
				{
					const uint16_t half = uint16_t(page.data[i] | (uint16_t(page.data[i + 1]) << 8));
					if (!IsValidLightmapHalf(half))
						return SetError(error, "invalid lightmap HDR half-float value");
				}
			}
		}
		for (const LightmapBinding &b : world.lightmap_bindings)
		{
			const Cell *cell = nullptr;
			if (!FindCell(world.cells, b.cell_id, &cell))
				return SetError(error, "lightmap binding references unknown cell");
			if (b.material_id != 0 && material_map.find(b.material_id) == material_map.end())
				return SetError(error, "lightmap binding references unknown material");
			if (b.owner_id != 0 && entity_map.find(b.owner_id) == entity_map.end())
				return SetError(error, "lightmap binding owner entity does not exist");
			bool page_found = false;
			for (const LightmapPage &page : world.lightmap_pages)
			{
				if (page.cell_id == b.cell_id && page.local_index == b.page_index)
				{
					page_found = true;
					break;
				}
			}
			if (!page_found)
				return SetError(error, "lightmap binding page index out of range");
			for (int a = 0; a < 2; ++a)
			{
				if (!IsFinite(b.uv_min[a]) || !IsFinite(b.uv_max[a]))
					return SetError(error, "non-finite lightmap binding UV bounds");
				if (b.uv_max[a] < b.uv_min[a])
					return SetError(error, "invalid lightmap binding UV bounds");
			}
		}
		std::unordered_map<std::string, bool> asset_paths;
		for (const Asset &a : world.assets)
		{
			if (a.path.empty() || !ValidateString(a.path, error))
				return SetError(error, "invalid or empty asset path");
			if (!asset_paths.emplace(a.path, true).second)
				return SetError(error, "duplicate asset path");
		}
		std::unordered_map<uint64_t, bool> visibility_seen;
		for (const CellVisibility &cv : world.visibility)
		{
			if (cv.cell_id == 0 || cell_map.find(cv.cell_id) == cell_map.end())
				return SetError(error, "visibility entry references unknown cell");
			if (!visibility_seen.emplace(cv.cell_id, true).second)
				return SetError(error, "duplicate visibility entry for cell");
			std::unordered_map<uint64_t, bool> visible_seen;
			for (uint64_t id : cv.visible_cells)
			{
				if (id == 0 || id == kGlobalCellId || cell_map.find(id) == cell_map.end())
					return SetError(error, "visibility references unknown cell");
				if (!visible_seen.emplace(id, true).second)
					return SetError(error, "duplicate cell in visibility list");
			}
		}
		if (!ValidateBakedData(world, error))
			return false;
		for (const RawChunk &raw : world.unknown_chunks)
		{
			if (raw.info.type == 0)
				return SetError(error, "invalid zero type in unknown chunk list");
			if (IsKnownChunkType(raw.info.type))
				return SetError(error, "unknown chunk list contains a known chunk type");
			if (raw.info.required())
				return SetError(error, "unknown optional chunk cannot be marked required");
			if (raw.payload.size() > kMaxChunkUncompressed)
				return SetError(error, "unknown optional chunk exceeds size limit");
		}
		return true;
	}

	bool ParseBytes(const uint8_t *data, size_t size, World &out, std::string &error, const ParseLimits *limits)
	{
		if (!data)
			return SetError(error, "null PXWM data");
		const ParseLimits default_limits;
		const ParseLimits &lim = limits ? *limits : default_limits;
		Header header;
		if (!ReadHeader(data, size, header, error))
			return false;
		if (header.chunk_count > lim.max_chunks)
			return SetError(error, "chunk count exceeds parser limit");
		const uint64_t dir_bytes = uint64_t(header.chunk_count) * uint64_t(kDirectoryEntrySize);
		if (header.chunk_dir_offset > header.file_size || dir_bytes > header.file_size - header.chunk_dir_offset)
			return SetError(error, "chunk directory exceeds file");
		if (header.chunk_dir_offset + dir_bytes < header.chunk_dir_offset)
			return SetError(error, "chunk directory offset overflow");
		std::vector<ChunkRecord> records;
		records.reserve(header.chunk_count);
		ByteReader dir(data + header.chunk_dir_offset, size_t(dir_bytes));
		for (uint32_t i = 0; i < header.chunk_count; ++i)
		{
			ChunkInfo info;
			if (!ReadChunkInfo(dir, info, error))
				return false;
			if (info.type == 0)
				return SetError(error, "invalid zero chunk type");
			if (info.cell_id == 0 || info.cell_id == kGlobalCellId)
			{
				if (info.cell_id == 0)
					return SetError(error, "invalid zero cell_id in chunk directory");
			}
			if (info.offset < header.header_size || (info.offset % kChunkAlignment) != 0)
				return SetError(error, "invalid chunk offset alignment/range");
			if (info.offset > header.file_size || info.stored_size > header.file_size - info.offset)
				return SetError(error, "chunk stored range exceeds file");
			if (info.uncompressed_size > lim.max_chunk_uncompressed)
				return SetError(error, "chunk uncompressed size exceeds parser limit");
			if (info.uncompressed_size > uint64_t(INT32_MAX) || info.stored_size > uint64_t(INT32_MAX))
				return SetError(error, "chunk size exceeds LZ4/V1 limit");
			uint32_t codec = info.codec();
			if (codec == 0 && info.stored_size != info.uncompressed_size)
				return SetError(error, "uncompressed chunk has mismatched sizes");
			if ((info.flags & kChunkCodecMask) != 0 && ((header.features_required | header.features_optional) & kFeatureCompressionLz4) == 0)
				return SetError(error, "compressed chunk without FEATURE_COMPRESSION_LZ4");
			records.push_back({ info, info.offset });
		}
		if (!dir.AtEnd())
			return SetError(error, "trailing bytes in PXWM chunk directory");
		// Validate no overlap among directory payloads and that payloads do not overlap header/directory.
		std::vector<std::pair<uint64_t, uint64_t>> ranges;
		for (const ChunkRecord &rec : records)
		{
			const uint64_t start = rec.info.offset;
			const uint64_t end = rec.info.offset + rec.info.stored_size;
			if (start < header.chunk_dir_offset + dir_bytes && end > header.header_size)
			{
				if (!(end <= header.header_size || start >= header.chunk_dir_offset + dir_bytes))
					return SetError(error, "chunk overlaps header or chunk directory");
			}
			for (const auto &r : ranges)
				if (start < r.second && end > r.first)
					return SetError(error, "chunks overlap");
			ranges.emplace_back(start, end);
		}
		// Decode/validate every chunk, separating known payloads and preserving unknown optional chunks.
		struct DecodedChunk
		{
			ChunkInfo info;
			std::vector<uint8_t> payload;
		};
		std::vector<DecodedChunk> chunks;
		chunks.reserve(records.size());
		std::vector<RawChunk> preserved_unknown;
		std::unordered_map<uint32_t, int> required_global_counts;
		for (const ChunkRecord &rec : records)
		{
			const ChunkInfo &info = rec.info;
			const bool known = IsKnownChunkType(info.type);
			if (!known && info.required())
				return SetError(error, "unsupported required chunk type " + ChunkTypeString(info.type));
			if (!known && info.version_major != kVersionMajor)
			{
				if (info.required())
					return SetError(error, "unsupported required chunk version");
				continue;
			}
			const bool wide_styles = info.type == kChunkBakedLighting && info.version_major == kBakedLightingWideStyles;
			if (known && info.version_major != kVersionMajor && !wide_styles)
			{
				if (info.required())
					return SetError(error, "unsupported required chunk major version");
				continue;
			}
			if (known && info.required() && info.cell_id == kGlobalCellId)
				required_global_counts[info.type]++;
			const uint8_t *stored = data + info.offset;
			std::vector<uint8_t> payload;
			if (info.codec() == kChunkCodecLz4)
			{
				payload.resize(size_t(info.uncompressed_size));
				if (info.uncompressed_size == 0 || info.stored_size == 0)
					return SetError(error, "invalid empty compressed chunk");
				int result = LZ4_decompress_safe(reinterpret_cast<const char *>(stored),
					reinterpret_cast<char *>(payload.data()), int(info.stored_size), int(info.uncompressed_size));
				if (result < 0 || uint64_t(result) != info.uncompressed_size)
					return SetError(error, "LZ4 decompression failed or size mismatch");
			}
			else
			{
				payload.assign(stored, stored + size_t(info.stored_size));
			}
			if (Crc32(payload.data(), payload.size()) != info.payload_crc32)
				return SetError(error, "chunk payload CRC mismatch");
			if (!known)
			{
				// Validate optional unknown chunk version/structure minimally and preserve it.
				if (info.version_major != kVersionMajor || info.version_minor != 0)
					continue; // unknown minor/version optional chunk is skipped, not preserved
				RawChunk raw;
				raw.info = info;
				raw.info.flags = uint16_t(raw.info.flags & ~(kChunkCodecMask | kChunkFlagRequired));
				raw.payload = std::move(payload);
				preserved_unknown.push_back(std::move(raw));
				continue;
			}
			chunks.push_back({ info, std::move(payload) });
		}
		for (const auto &kv : required_global_counts)
		{
			if (kv.second > 1 && (kv.first == kChunkInfo || kv.first == kChunkStrings
				|| kv.first == kChunkMaterials || kv.first == kChunkEntities || kv.first == kChunkCells))
				return SetError(error, "multiple required global chunks of type " + ChunkTypeString(kv.first));
		}
		auto findChunk = [&](uint32_t type, const DecodedChunk **outChunk) -> bool
		{
			*outChunk = nullptr;
			for (const DecodedChunk &c : chunks)
			{
				if (c.info.type == type)
				{
					*outChunk = &c;
					return true;
				}
			}
			return false;
		};
		const DecodedChunk *info_chunk = nullptr, *strings_chunk = nullptr, *materials_chunk = nullptr,
			*entities_chunk = nullptr, *cells_chunk = nullptr;
		if (!findChunk(kChunkInfo, &info_chunk) || !info_chunk || !info_chunk->info.required())
			return SetError(error, "missing required INFO chunk");
		if (!findChunk(kChunkStrings, &strings_chunk) || !strings_chunk || !strings_chunk->info.required())
			return SetError(error, "missing required STRS chunk");
		if (!findChunk(kChunkMaterials, &materials_chunk) || !materials_chunk || !materials_chunk->info.required())
			return SetError(error, "missing required MATL chunk");
		if (!findChunk(kChunkEntities, &entities_chunk) || !entities_chunk || !entities_chunk->info.required())
			return SetError(error, "missing required ENTS chunk");
		if (!findChunk(kChunkCells, &cells_chunk) || !cells_chunk || !cells_chunk->info.required())
			return SetError(error, "missing required CELL chunk");
		World parsed;
		parsed.header = header;
		parsed.source_chunks = records;
		parsed.unknown_chunks = std::move(preserved_unknown);
		{
			ByteReader r(info_chunk->payload.data(), info_chunk->payload.size());
			if (info_chunk->payload.size() != kInfoPayloadSize)
				return SetError(error, "invalid INFO chunk size");
			if (!r.U32(parsed.info.flags) || !r.U32(parsed.info.cell_size))
				return SetError(error, "truncated INFO chunk");
			for (int a = 0; a < 3; ++a)
			{
				uint64_t v = 0;
				if (!r.U64(v)) return SetError(error, "truncated INFO grid origin");
				parsed.info.grid_origin[a] = int64_t(v);
			}
			for (int a = 0; a < 3; ++a) if (!r.F64(parsed.info.world_min[a])) return SetError(error, "truncated INFO world bounds");
			for (int a = 0; a < 3; ++a) if (!r.F64(parsed.info.world_max[a])) return SetError(error, "truncated INFO world bounds");
			if (!r.AtEnd()) return SetError(error, "trailing bytes in INFO chunk");
		}
		{
			ByteReader r(strings_chunk->payload.data(), strings_chunk->payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > (1u << 20) || count > r.Remaining() / 4)
				return SetError(error, "invalid string table count/payload");
			parsed.strings.resize(count);
			for (uint32_t i = 0; i < count; ++i)
			{
				uint32_t len = 0;
				if (!r.U32(len) || len > 1024u * 1024u || len > r.Remaining())
					return SetError(error, "invalid string length");
				parsed.strings[i].resize(len);
				if (len && !r.Bytes(parsed.strings[i].data(), len))
					return SetError(error, "truncated string");
				if (!ValidateString(parsed.strings[i], error))
					return false;
			}
			if (!r.AtEnd()) return SetError(error, "trailing bytes in STRS chunk");
		}
		auto stringAt = [&](uint32_t ref, std::string &outStr) -> bool
		{
			return CheckStringRef(parsed.strings, ref, outStr, error);
		};
		{
			ByteReader r(materials_chunk->payload.data(), materials_chunk->payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > 65536 || count > r.Remaining() / 28)
				return SetError(error, "invalid material count/payload");
			parsed.materials.reserve(count);
			for (uint32_t i = 0; i < count; ++i)
			{
				Material m;
				uint32_t name_ref = 0, tex_ref = 0, reserved = 0;
				if (!r.U32(m.id) || !r.U32(name_ref) || !r.U32(tex_ref) || !r.U32(m.shader)
					|| !r.U32(m.flags) || !r.U32(m.surface_flags) || !r.U32(reserved))
					return SetError(error, "truncated material record");
				if (reserved != 0) return SetError(error, "non-zero material reserved field");
				if (!stringAt(name_ref, m.name) || !stringAt(tex_ref, m.base_texture))
					return false;
				parsed.materials.push_back(std::move(m));
			}
			if (!r.AtEnd()) return SetError(error, "trailing bytes in MATL chunk");
		}
		{
			ByteReader r(entities_chunk->payload.data(), entities_chunk->payload.size());
			uint32_t count = 0;
			if (!r.U32(count) || count > 1000000 || count > r.Remaining() / 64)
				return SetError(error, "invalid entity count/payload");
			parsed.entities.reserve(count);
			for (uint32_t i = 0; i < count; ++i)
			{
				Entity e;
				uint32_t class_ref = 0, kv_count = 0;
				if (!r.U64(e.id) || !r.U32(class_ref))
					return SetError(error, "truncated entity record");
				for (int a = 0; a < 3; ++a) if (!r.F64(e.origin[a])) return SetError(error, "truncated entity origin");
				for (int a = 0; a < 3; ++a) if (!r.F32(e.angles[a])) return SetError(error, "truncated entity angles");
				if (!r.U64(e.cell_id) || !r.U32(e.flags) || !r.U32(kv_count))
					return SetError(error, "truncated entity record");
				if (kv_count > 4096)
					return SetError(error, "entity key/value count exceeds limit");
				if (!stringAt(class_ref, e.classname))
					return false;
				e.keyvalues.reserve(kv_count);
				for (uint32_t k = 0; k < kv_count; ++k)
				{
					uint32_t key_ref = 0, value_ref = 0;
					if (!r.U32(key_ref) || !r.U32(value_ref))
						return SetError(error, "truncated entity key/value");
					std::string key, value;
					if (!stringAt(key_ref, key) || !stringAt(value_ref, value))
						return false;
					e.keyvalues.emplace_back(std::move(key), std::move(value));
				}
				parsed.entities.push_back(std::move(e));
			}
			if (!r.AtEnd()) return SetError(error, "trailing bytes in ENTS chunk");
		}
		if (!ParseCellChunk(cells_chunk->payload, parsed.cells, error))
			return false;
		for (const DecodedChunk &c : chunks)
		{
			switch (c.info.type)
			{
			case kChunkInfo:
			case kChunkStrings:
			case kChunkMaterials:
			case kChunkEntities:
			case kChunkCells:
				break;
			case kChunkGeometry:
				if (!ParseGeometryChunk(c.payload, c.info.cell_id, parsed.meshes, error))
					return false;
				break;
			case kChunkCollision:
				if (!ParseCollisionChunk(c.payload, c.info.cell_id, parsed.collision_shapes, error))
					return false;
				break;
			case kChunkPatches:
				if (ParsePatchChunk(c.payload, c.info.cell_id, parsed.patches, error))
					break;
				return false;
			case kChunkWorldLights:
				if (!ParseLightsChunk(c.payload, c.info.cell_id, parsed.lights, error))
					return false;
				break;
			case kChunkLightmaps:
				if (!ParseLightmapsChunk(c.payload, c.info.cell_id, parsed.lightmap_pages, parsed.lightmap_bindings, error))
					return false;
				break;
			case kChunkLightProbes:
				if (!ParseLightProbesChunk(c.payload, c.info.cell_id, parsed.light_probes, error))
					return false;
				break;
			case kChunkAssets:
				if (!ParseAssetsChunk(c.payload, parsed.assets, parsed.strings, error))
					return false;
				break;
			case kChunkVisibility:
				if (!ParseVisibilityChunk(c.payload, parsed.visibility, error))
					return false;
				break;
			case kChunkCubemaps:
				if (!ParseCubemapsChunk(c.payload, parsed.cubemaps, error))
					return false;
				break;
			case kChunkClipHulls:
				if (!ParseClipHullsChunk(c.payload, parsed.clip_hulls, error))
					return false;
				break;
			case kChunkAmbientProbes:
				if (!ParseAmbientProbesChunk(c.payload, parsed, error))
					return false;
				break;
			case kChunkLightSources:
				if (!ParseLightSourcesChunk(c.payload, parsed.light_sources, error))
					return false;
				break;
			case kChunkSurfaceFaces:
				if (!ParseSurfaceFacesChunk(c.payload, parsed.surface_faces, error))
					return false;
				break;
			case kChunkTextures:
				if (!ParseTexturesChunk(c.payload, parsed.textures, parsed.strings, error))
					return false;
				break;
			case kChunkModelLight:
				if (!ParseModelLightChunk(c.payload, parsed.model_light, error))
					return false;
				break;
			default:
				break;
			}
		}
		for (const DecodedChunk &c : chunks)
			if (c.info.type == kChunkBakedLighting && !ParseBakedLightingChunk(c.payload, c.info.version_major, c.info.cell_id, parsed.meshes, error))
				return false;
		if (!ValidateWorld(parsed, error))
			return false;
		out = std::move(parsed);
		error.clear();
		return true;
	}

	bool ParseFile(const std::string &path, World &out, std::string &error, const ParseLimits *limits)
	{
		FILE *f = std::fopen(path.c_str(), "rb");
		if (!f)
			return SetError(error, "cannot open PXWM file: " + path);
#if defined(_WIN32)
		if (_fseeki64(f, 0, SEEK_END) != 0)
#else
		if (fseeko(f, 0, SEEK_END) != 0)
#endif
		{
			std::fclose(f);
			return SetError(error, "cannot seek PXWM file");
		}
#if defined(_WIN32)
		int64_t len = _ftelli64(f);
		if (len < 0 || _fseeki64(f, 0, SEEK_SET) != 0)
#else
		off_t pos = ftello(f);
		int64_t len = int64_t(pos);
		if (pos < 0 || fseeko(f, 0, SEEK_SET) != 0)
#endif
		{
			std::fclose(f);
			return SetError(error, "cannot determine PXWM file size");
		}
		std::vector<uint8_t> data(static_cast<size_t>(len));
		size_t got = data.empty() ? 0 : std::fread(data.data(), 1, data.size(), f);
		std::fclose(f);
		if (got != data.size())
			return SetError(error, "short read while reading PXWM file");
		return ParseBytes(data.data(), data.size(), out, error, limits);
	}

	bool WriteBytes(const World &world, std::vector<uint8_t> &out, std::string &error, const WriteOptions *options)
	{
		if (!ValidateWorld(world, error))
			return false;
		const WriteOptions default_options;
		const WriteOptions &opt = options ? *options : default_options;
		std::unordered_map<std::string, uint32_t> string_lookup;
		if (!BuildStringLookup(world, string_lookup, error))
			return false;
		std::vector<OutChunk> chunks;
		uint64_t features_required = kFeatureCells | kFeatureMesh | kFeatureSeparateCollision;
		uint64_t features_optional = 0;
		auto addChunk = [&](uint32_t type, uint16_t flags, uint8_t vmaj, uint8_t vmin, uint64_t cell, std::vector<uint8_t> payload)
		{
			OutChunk c;
			c.type = type;
			c.flags = flags;
			c.version_major = vmaj;
			c.version_minor = vmin;
			c.cell_id = cell;
			c.payload = std::move(payload);
			chunks.push_back(std::move(c));
		};
		{
			ByteWriter w;
			w.U32(world.info.flags);
			w.U32(world.info.cell_size);
			for (int a = 0; a < 3; ++a) w.U64(uint64_t(world.info.grid_origin[a]));
			for (int a = 0; a < 3; ++a) w.F64(world.info.world_min[a]);
			for (int a = 0; a < 3; ++a) w.F64(world.info.world_max[a]);
			addChunk(kChunkInfo, kChunkFlagRequired, 1, 0, kGlobalCellId, std::move(w.data));
		}
		{
			// Build the string table with all referenced records.
			std::vector<std::string> strings = world.strings;
			std::unordered_map<std::string, uint32_t> index;
			for (uint32_t i = 0; i < strings.size(); ++i)
			{
				if (!ValidateString(strings[i], error)) return false;
				index[strings[i]] = i;
			}
			auto addString = [&](const std::string &s) -> uint32_t
			{
				auto it = index.find(s);
				if (it != index.end()) return it->second;
				uint32_t id = uint32_t(strings.size());
				strings.push_back(s);
				index[s] = id;
				return id;
			};
			for (const Material &m : world.materials) { addString(m.name); addString(m.base_texture); }
			for (const Asset &a : world.assets) addString(a.path);
			for (const EmbeddedTexture &t : world.textures) addString(t.name);
			for (const Entity &e : world.entities)
			{
				addString(e.classname);
				for (const auto &kv : e.keyvalues) { addString(kv.first); addString(kv.second); }
			}
			for (const std::string &s : strings)
				if (!ValidateString(s, error)) return false;
			string_lookup = index;
			ByteWriter w;
			w.U32(uint32_t(strings.size()));
			for (const std::string &s : strings)
			{
				w.U32(uint32_t(s.size()));
				w.Bytes(s.data(), s.size());
			}
			addChunk(kChunkStrings, kChunkFlagRequired, 1, 0, kGlobalCellId, std::move(w.data));
		}
		{
			ByteWriter w;
			w.U32(uint32_t(world.materials.size()));
			for (const Material &m : world.materials)
			{
				w.U32(m.id);
				w.U32(StringRef(string_lookup, m.name));
				w.U32(StringRef(string_lookup, m.base_texture));
				w.U32(m.shader);
				w.U32(m.flags);
				w.U32(m.surface_flags);
				w.U32(0);
			}
			addChunk(kChunkMaterials, kChunkFlagRequired, 1, 0, kGlobalCellId, std::move(w.data));
		}
		if (!world.assets.empty())
		{
			ByteWriter w;
			w.U32(uint32_t(world.assets.size()));
			for (const Asset &a : world.assets)
			{
				w.U32(StringRef(string_lookup, a.path));
				w.U32(a.flags);
				w.U32(a.crc32);
				w.U64(a.expected_size);
			}
			addChunk(kChunkAssets, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		{
			ByteWriter w;
			w.U32(uint32_t(world.entities.size()));
			for (const Entity &e : world.entities)
			{
				w.U64(e.id);
				w.U32(StringRef(string_lookup, e.classname));
				for (double d : e.origin) w.F64(d);
				for (float f : e.angles) w.F32(f);
				w.U64(e.cell_id);
				w.U32(e.flags);
				w.U32(uint32_t(e.keyvalues.size()));
				for (const auto &kv : e.keyvalues)
				{
					w.U32(StringRef(string_lookup, kv.first));
					w.U32(StringRef(string_lookup, kv.second));
				}
			}
			addChunk(kChunkEntities, kChunkFlagRequired, 1, 0, kGlobalCellId, std::move(w.data));
		}
		{
			ByteWriter w;
			w.U32(uint32_t(world.cells.size()));
			for (const Cell &cell : world.cells)
			{
				w.U64(cell.id);
				for (int a = 0; a < 3; ++a) w.U64(uint64_t(cell.origin[a]));
				for (float f : cell.local_min) w.F32(f);
				for (float f : cell.local_max) w.F32(f);
				w.U32(cell.flags);
				w.U32(uint32_t(cell.neighbors.size()));
				for (uint64_t nb : cell.neighbors) w.U64(nb);
			}
			addChunk(kChunkCells, kChunkFlagRequired, 1, 0, kGlobalCellId, std::move(w.data));
		}
		if (!world.cubemaps.empty())
		{
			ByteWriter w;
			w.U32(uint32_t(world.cubemaps.size()));
			for (const Cubemap &c : world.cubemaps)
			{
				for (int a = 0; a < 3; ++a) w.U32(uint32_t(c.origin[a]));
				w.U32(c.size);
			}
			addChunk(kChunkCubemaps, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		if (!world.clip_hulls.models.empty())
		{
			if (!ValidateClipHulls(world.clip_hulls, error))
				return false;
			ByteWriter w;
			w.U32(uint32_t(world.clip_hulls.planes.size()));
			w.U32(uint32_t(world.clip_hulls.nodes.size()));
			w.U32(uint32_t(world.clip_hulls.models.size()));
			for (const ClipPlane &p : world.clip_hulls.planes)
			{
				for (float f : p.normal) w.F32(f);
				w.F32(p.dist);
				w.U32(uint32_t(p.type));
			}
			for (const ClipNode &n : world.clip_hulls.nodes)
			{
				w.U32(uint32_t(n.plane));
				for (int32_t child : n.children) w.U32(uint32_t(child));
			}
			for (const ClipModel &m : world.clip_hulls.models)
			{
				for (float f : m.mins) w.F32(f);
				for (float f : m.maxs) w.F32(f);
				for (int32_t head : m.headnode) w.U32(uint32_t(head));
				w.U32(m.flags);
			}
			addChunk(kChunkClipHulls, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		// Group meshes/colliders by cell id in deterministic order.
		std::map<uint64_t, std::vector<const Mesh *>> meshes_by_cell;
		for (const Mesh &m : world.meshes) meshes_by_cell[m.cell_id].push_back(&m);
		for (const auto &kv : meshes_by_cell)
		{
			std::vector<uint8_t> payload;
			if (!WriteGeometryChunk(kv.second, payload, error)) return false;
			addChunk(kChunkGeometry, kChunkFlagRequired, 1, 0, kv.first, std::move(payload));
		}
		std::map<uint64_t, std::vector<const CollisionShape *>> coll_by_cell;
		for (const CollisionShape &s : world.collision_shapes) coll_by_cell[s.cell_id].push_back(&s);
		for (const auto &kv : coll_by_cell)
		{
			std::vector<uint8_t> payload;
			if (!WriteCollisionChunk(kv.second, payload, error)) return false;
			addChunk(kChunkCollision, kChunkFlagRequired, 1, 0, kv.first, std::move(payload));
		}
		for (const Patch &patch : world.patches)
		{
			std::vector<uint8_t> payload;
			if (!WritePatchPayload(patch, payload, error)) return false;
			features_optional |= kFeatureCurveSource;
			addChunk(kChunkPatches, 0, 1, 0, patch.cell_id, std::move(payload));
		}
		std::map<uint64_t, std::vector<const Light *>> lights_by_cell;
		for (const Light &light : world.lights) lights_by_cell[light.cell_id].push_back(&light);
		for (const auto &kv : lights_by_cell)
		{
			std::vector<uint8_t> payload;
			WriteLightsPayload(kv.second, payload);
			addChunk(kChunkWorldLights, 0, 1, 0, kv.first, std::move(payload));
		}
		std::map<uint64_t, std::vector<const LightmapBinding *>> bindings_by_cell;
		for (const LightmapBinding &b : world.lightmap_bindings) bindings_by_cell[b.cell_id].push_back(&b);
		std::set<uint64_t> lmap_cells;
		for (const auto &kv : bindings_by_cell) lmap_cells.insert(kv.first);
		for (const LightmapPage &page : world.lightmap_pages) lmap_cells.insert(page.cell_id);
		bool has_lmap_ldr = false;
		bool has_lmap_hdr = false;
		for (const LightmapPage &page : world.lightmap_pages)
		{
			if (page.format == kLightmapFormatHdrRgb16f)
				has_lmap_hdr = true;
			else
				has_lmap_ldr = true;
		}
		if (has_lmap_ldr)
			features_optional |= kFeatureLightmapLdr;
		if (has_lmap_hdr)
			features_optional |= kFeatureLightmapHdr;
		if (!lmap_cells.empty())
		{
			for (uint64_t cell_id : lmap_cells)
			{
				std::vector<const LightmapPage *> cell_pages;
				for (const LightmapPage &page : world.lightmap_pages)
					if (page.cell_id == cell_id) cell_pages.push_back(&page);
				std::sort(cell_pages.begin(), cell_pages.end(), [](const LightmapPage *a, const LightmapPage *b) {
					return a->local_index < b->local_index;
				});
				ByteWriter w;
				w.U32(uint32_t(cell_pages.size()));
				for (const LightmapPage *page : cell_pages)
				{
					w.U32(page->width);
					w.U32(page->height);
					w.U32(page->format);
					w.U32(uint32_t(page->data.size()));
					w.Bytes(page->data.data(), page->data.size());
				}
				auto bit = bindings_by_cell.find(cell_id);
				const std::vector<const LightmapBinding *> &cell_bindings = bit != bindings_by_cell.end() ? bit->second : std::vector<const LightmapBinding *>();
				w.U32(uint32_t(cell_bindings.size()));
				for (const LightmapBinding *b : cell_bindings)
				{
					w.U32(b->material_id);
					w.U64(b->owner_id);
					w.U32(b->page_index);
					w.F32(b->uv_min[0]);
					w.F32(b->uv_min[1]);
					w.F32(b->uv_max[0]);
					w.F32(b->uv_max[1]);
				}
				addChunk(kChunkLightmaps, 0, 1, 0, cell_id, std::move(w.data));
			}
		}
		std::map<uint64_t, std::vector<const LightProbe *>> probes_by_cell;
		for (const LightProbe &p : world.light_probes) probes_by_cell[p.cell_id].push_back(&p);
		for (const auto &kv : probes_by_cell)
		{
			ByteWriter w;
			w.U32(uint32_t(kv.second.size()));
			for (const LightProbe *p : kv.second)
			{
				for (int a = 0; a < 3; ++a) w.F32(p->position[a]);
				for (int band = 0; band < 9; ++band)
					for (int channel = 0; channel < 3; ++channel) w.F32(p->sh[band][channel]);
			}
			features_optional |= kFeatureLightProbes;
			addChunk(kChunkLightProbes, 0, 1, 0, kv.first, std::move(w.data));
		}
		if (!world.visibility.empty())
		{
			ByteWriter w;
			w.U32(uint32_t(world.visibility.size()));
			for (const CellVisibility &cv : world.visibility)
			{
				w.U64(cv.cell_id);
				w.U32(uint32_t(cv.visible_cells.size()));
				for (uint64_t id : cv.visible_cells) w.U64(id);
			}
			features_optional |= kFeatureVisibilityCells;
			addChunk(kChunkVisibility, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		for (const auto &kv : meshes_by_cell)
		{
			bool any = false;
			uint8_t version = 1;
			for (const Mesh *mesh : kv.second)
			{
				any |= mesh->baked.present;
				for (uint16_t style : mesh->baked.styles)
				{
					if (style >= kMaxLightStyles)
						return SetError(error, "invalid baked light style");
					if (style > kNoLightStyle)
						version = kBakedLightingWideStyles; // keeps other files readable for older versions
				}
			}
			if (!any)
				continue;
			ByteWriter w;
			w.U32(uint32_t(kv.second.size()));
			for (const Mesh *mesh : kv.second)
			{
				const BakedLighting &b = mesh->baked;
				w.U32(b.present ? 1 : 0);
				w.U32(b.page);
				w.U32(b.deluxe_page);
				w.U32(b.hdr_page);
				for (uint16_t style : b.styles)
				{
					if (version == kBakedLightingWideStyles) w.U16(style);
					else w.U8(uint8_t(style));
				}
				w.U32(uint32_t(b.uvs.size() / 8));
				for (float f : b.uvs) w.F32(f);
			}
			addChunk(kChunkBakedLighting, 0, version, 0, kv.first, std::move(w.data));
		}
		if (!world.ambient_groups.empty())
		{
			ByteWriter w;
			w.U32(uint32_t(world.ambient_groups.size()));
			w.U32(uint32_t(world.ambient_probes.size()));
			for (const AmbientGroup &g : world.ambient_groups)
			{
				for (float f : g.mins) w.F32(f);
				for (float f : g.maxs) w.F32(f);
				w.U32(g.first_probe);
				w.U32(g.probe_count);
			}
			for (const AmbientProbe &p : world.ambient_probes)
			{
				for (float f : p.origin) w.F32(f);
				w.Bytes(&p.color[0][0], 18);
			}
			addChunk(kChunkAmbientProbes, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		if (!world.light_sources.empty())
		{
			ByteWriter w;
			w.U32(uint32_t(world.light_sources.size()));
			for (const LightSource &l : world.light_sources)
			{
				w.U32(l.emit_type); w.U32(l.style); w.U32(l.falloff); w.U32(uint32_t(l.submodel));
				for (float f : l.origin) w.F32(f);
				for (float f : l.intensity) w.F32(f);
				for (float f : l.normal) w.F32(f);
				w.F32(l.stopdot); w.F32(l.stopdot2); w.F32(l.fade); w.F32(l.radius);
			}
			addChunk(kChunkLightSources, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		if (!world.surface_faces.faces.empty())
		{
			const SurfaceFaces &s = world.surface_faces;
			ByteWriter w;
			w.U32(uint32_t(s.textures.size()));
			w.U32(uint32_t(s.faces.size()));
			w.U32(uint32_t(s.vertices.size() / 3));
			for (const SurfaceTexture &t : s.textures)
			{
				char name[64] = {};
				std::memcpy(name, t.name.data(), std::min<size_t>(t.name.size(), 63));
				w.Bytes(name, sizeof(name));
				w.U32(t.width);
				w.U32(t.height);
			}
			for (const SurfaceFace &f : s.faces)
			{
				w.U32(f.node); w.U32(f.texture); w.U32(f.first_vertex); w.U32(f.vertex_count);
			}
			for (float v : s.vertices) w.F32(v);
			addChunk(kChunkSurfaceFaces, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		if (!world.model_light.empty())
		{
			ByteWriter w;
			w.U32(uint32_t(world.model_light.size()));
			for (const ModelLight &block : world.model_light)
			{
				w.U32(block.format);
				w.U32(uint32_t(block.data.size()));
				w.Bytes(block.data.data(), block.data.size());
			}
			addChunk(kChunkModelLight, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		for (const EmbeddedTexture &t : world.textures)
		{
			ByteWriter w;
			w.U32(StringRef(string_lookup, t.name));
			w.U32(uint32_t(t.miptex.size()));
			w.Bytes(t.miptex.data(), t.miptex.size());
			addChunk(kChunkTextures, 0, 1, 0, kGlobalCellId, std::move(w.data));
		}
		for (const RawChunk &raw : world.unknown_chunks)
		{
			OutChunk c;
			c.type = raw.info.type;
			c.flags = 0;
			c.version_major = raw.info.version_major;
			c.version_minor = raw.info.version_minor;
			c.cell_id = raw.info.cell_id;
			c.payload = raw.payload;
			chunks.push_back(std::move(c));
		}
		// Compress and prepare final chunk layout, retaining original sizes/CRCs.
		struct PreparedChunk
		{
			uint32_t type = 0;
			uint16_t flags = 0;
			uint8_t version_major = 1;
			uint8_t version_minor = 0;
			uint64_t cell_id = kGlobalCellId;
			std::vector<uint8_t> stored;
			uint64_t uncompressed_size = 0;
			uint32_t crc = 0;
			bool compressed = false;
		};
		std::vector<PreparedChunk> prepared;
		prepared.reserve(chunks.size());
		for (OutChunk &c : chunks)
		{
			PreparedChunk p;
			p.type = c.type;
			p.flags = c.flags;
			p.version_major = c.version_major;
			p.version_minor = c.version_minor;
			p.cell_id = c.cell_id;
			p.uncompressed_size = uint64_t(c.payload.size());
			p.crc = Crc32(c.payload.data(), c.payload.size());
			p.stored = c.payload;
			if (opt.compress && c.payload.size() >= opt.min_compress_size && !c.payload.empty())
			{
				if (c.payload.size() > size_t(INT32_MAX))
					return SetError(error, "chunk too large for LZ4");
				int bound = LZ4_compressBound(int(c.payload.size()));
				if (bound <= 0)
					return SetError(error, "LZ4_compressBound failed");
				std::vector<uint8_t> packed(static_cast<size_t>(bound));
				int n = LZ4_compress_default(reinterpret_cast<const char *>(c.payload.data()),
					reinterpret_cast<char *>(packed.data()), int(c.payload.size()), bound);
				if (n > 0 && size_t(n) < c.payload.size())
				{
					packed.resize(size_t(n));
					p.stored = std::move(packed);
					p.flags = uint16_t((p.flags & ~kChunkCodecMask) | (kChunkCodecLz4 << kChunkCodecShift));
					p.compressed = true;
					if (p.flags & kChunkFlagRequired)
						features_required |= kFeatureCompressionLz4;
					else
						features_optional |= kFeatureCompressionLz4;
				}
			}
			prepared.push_back(std::move(p));
		}
		Header header;
		header.features_required = features_required;
		header.features_optional = features_optional;
		header.chunk_count = uint32_t(prepared.size());
		header.header_size = kHeaderSize;
		header.chunk_dir_offset = kHeaderSize;
		header.chunk_dir_entry_size = kDirectoryEntrySize;
		header.flags = 1;
		uint64_t cursor = uint64_t(kHeaderSize) + uint64_t(header.chunk_count) * kDirectoryEntrySize;
		cursor = (cursor + kChunkAlignment - 1) & ~uint64_t(kChunkAlignment - 1);
		std::vector<ChunkInfo> infos;
		infos.reserve(prepared.size());
		for (const PreparedChunk &p : prepared)
		{
			ChunkInfo info;
			info.type = p.type;
			info.flags = p.flags;
			info.version_major = p.version_major;
			info.version_minor = p.version_minor;
			info.cell_id = p.cell_id;
			info.offset = cursor;
			info.stored_size = uint64_t(p.stored.size());
			info.uncompressed_size = p.uncompressed_size;
			info.payload_crc32 = p.crc;
			infos.push_back(info);
			cursor += info.stored_size;
			cursor = (cursor + kChunkAlignment - 1) & ~uint64_t(kChunkAlignment - 1);
		}
		header.file_size = cursor;
		header.header_crc32 = 0;
		ByteWriter header_writer;
		WriteHeader(header_writer, header);
		header.header_crc32 = Crc32(header_writer.data.data(), 56);
		ByteWriter w;
		WriteHeader(w, header);
		for (const ChunkInfo &info : infos)
			WriteChunkInfo(w, info);
		w.PadTo(kChunkAlignment);
		for (const PreparedChunk &p : prepared)
		{
			w.Bytes(p.stored.data(), p.stored.size());
			w.PadTo(kChunkAlignment);
		}
		if (w.Size() != header.file_size)
			return SetError(error, "internal writer size mismatch");
		out = std::move(w.data);
		error.clear();
		return true;
	}

	bool WriteFile(const World &world, const std::string &path, std::string &error, const WriteOptions *options)
	{
		std::vector<uint8_t> bytes;
		if (!WriteBytes(world, bytes, error, options))
			return false;
		FILE *f = std::fopen(path.c_str(), "wb");
		if (!f)
			return SetError(error, "cannot open PXWM output file: " + path);
		size_t written = bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), f);
		bool ok = written == bytes.size() && std::fclose(f) == 0;
		if (!ok)
			return SetError(error, "failed to write PXWM file");
		error.clear();
		return true;
	}

	bool DumpWorld(const World &world, const ChunkRecord *chunks, size_t chunk_count, std::string &summary, std::string &error)
	{
		(void)error;
		std::ostringstream s;
		s << "PXWM " << world.header.version_major << "." << world.header.version_minor
			<< " chunk_count=" << world.header.chunk_count
			<< " features_required=0x" << std::hex << world.header.features_required
			<< " features_optional=0x" << world.header.features_optional << std::dec << "\n";
		s << "world_bounds=[" << world.info.world_min[0] << "," << world.info.world_min[1] << "," << world.info.world_min[2]
			<< "]..[" << world.info.world_max[0] << "," << world.info.world_max[1] << "," << world.info.world_max[2]
			<< "] cell_size=" << world.info.cell_size << " grid_origin=("
			<< world.info.grid_origin[0] << "," << world.info.grid_origin[1] << "," << world.info.grid_origin[2] << ")\n";
		if (chunks && chunk_count)
		{
			s << "chunks=" << chunk_count << ":\n";
			for (size_t i = 0; i < chunk_count; ++i)
			{
				const ChunkInfo &ci = chunks[i].info;
				s << "  " << ChunkTypeString(ci.type) << " cell=" << (ci.cell_id == kGlobalCellId ? std::string("global") : std::to_string(ci.cell_id))
					<< " flags=0x" << std::hex << ci.flags << std::dec
					<< " ver=" << int(ci.version_major) << "." << int(ci.version_minor)
					<< " offset=" << ci.offset << " stored=" << ci.stored_size
					<< " raw=" << ci.uncompressed_size << " crc=0x" << std::hex << ci.payload_crc32 << std::dec << "\n";
			}
		}
		s << "cells=" << world.cells.size() << ":\n";
		for (const Cell &c : world.cells)
		{
			s << "  cell " << c.id << " origin=(" << c.origin[0] << "," << c.origin[1] << "," << c.origin[2] << ") local=["
				<< c.local_min[0] << "," << c.local_min[1] << "," << c.local_min[2] << "]..["
				<< c.local_max[0] << "," << c.local_max[1] << "," << c.local_max[2] << "] neighbors=" << c.neighbors.size() << "\n";
		}
		s << "materials=" << world.materials.size() << "\n";
		for (const Material &m : world.materials)
			s << "  material " << m.id << " " << m.name << " texture=" << m.base_texture << " shader=" << m.shader << " flags=0x" << std::hex << m.flags << std::dec << "\n";
		if (!world.assets.empty())
		{
			s << "assets=" << world.assets.size() << "\n";
			for (const Asset &a : world.assets)
				s << "  asset " << a.path << " size=" << a.expected_size << " crc=0x" << std::hex << a.crc32 << std::dec << " flags=" << a.flags << "\n";
		}
		s << "entities=" << world.entities.size() << "\n";
		for (const Entity &e : world.entities)
		{
			s << "  entity " << e.id << " " << e.classname << " origin=(" << e.origin[0] << "," << e.origin[1] << "," << e.origin[2] << ")";
			for (const auto &kv : e.keyvalues) s << " " << kv.first << "=" << kv.second;
			s << "\n";
		}
		size_t vertex_total = 0, index_total = 0;
		for (const Mesh &m : world.meshes) { vertex_total += m.vertices.size(); index_total += m.indices.size(); }
		s << "meshes=" << world.meshes.size() << " vertices=" << vertex_total << " indices=" << index_total << "\n";
		for (const Mesh &m : world.meshes)
			s << "  mesh cell=" << (m.cell_id == kGlobalCellId ? std::string("global") : std::to_string(m.cell_id))
				<< " owner=" << m.owner_id << " quads/tris=" << m.indices.size() / 3 << " submeshes=" << m.submeshes.size() << "\n";
		size_t collision_tris = 0;
		for (const CollisionShape &c : world.collision_shapes) collision_tris += c.indices.size() / 3;
		s << "collision_shapes=" << world.collision_shapes.size() << " collision_tris=" << collision_tris << "\n";
		s << "patches=" << world.patches.size() << " lights=" << world.lights.size() << " unknown_optional_chunks=" << world.unknown_chunks.size() << "\n";
		for (const Patch &p : world.patches)
			s << "  patch cell=" << p.cell_id << " owner=" << p.owner_id << " grid=" << p.u_count << "x" << p.v_count
				<< " tolerance=" << p.tolerance << " material=" << p.material_id << "\n";
		for (const Light &l : world.lights)
			s << "  light " << l.id << " type=" << l.type << " origin=(" << l.origin[0] << "," << l.origin[1] << "," << l.origin[2]
				<< ") color=(" << l.color[0] << "," << l.color[1] << "," << l.color[2] << ") intensity=" << l.intensity << " radius=" << l.radius << "\n";
		if (!world.light_probes.empty())
		{
			s << "light_probes=" << world.light_probes.size() << "\n";
			for (const LightProbe &p : world.light_probes)
				s << "  probe cell=" << (p.cell_id == kGlobalCellId ? std::string("global") : std::to_string(p.cell_id))
					<< " pos=(" << p.position[0] << "," << p.position[1] << "," << p.position[2] << ") sh0=("
					<< p.sh[0][0] << "," << p.sh[0][1] << "," << p.sh[0][2] << ")\n";
		}
		if (!world.lightmap_bindings.empty() || !world.lightmap_pages.empty())
		{
			s << "lightmap_pages=" << world.lightmap_pages.size() << " lightmap_bindings=" << world.lightmap_bindings.size() << "\n";
			for (const LightmapPage &page : world.lightmap_pages)
				s << "  lightmap_page cell=" << (page.cell_id == kGlobalCellId ? std::string("global") : std::to_string(page.cell_id))
					<< " index=" << page.local_index << " size=" << page.width << "x" << page.height
					<< " format=" << (page.format == kLightmapFormatHdrRgb16f ? "rgb16f" : "rgb8")
					<< " bytes=" << page.data.size() << "\n";
			for (const LightmapBinding &b : world.lightmap_bindings)
				s << "  lightmap cell=" << (b.cell_id == kGlobalCellId ? std::string("global") : std::to_string(b.cell_id))
					<< " material=" << b.material_id << " page=" << b.page_index
					<< " uv=(" << b.uv_min[0] << "," << b.uv_min[1] << ")-(" << b.uv_max[0] << "," << b.uv_max[1] << ")\n";
		}
		if (!world.visibility.empty())
		{
			s << "visibility_cells=" << world.visibility.size() << "\n";
			for (const CellVisibility &cv : world.visibility)
			{
				s << "  visibility " << cv.cell_id << " count=" << cv.visible_cells.size() << ":";
				for (uint64_t id : cv.visible_cells) s << " " << id;
				s << "\n";
			}
		}
		if (world.meshes.empty() || world.collision_shapes.empty())
			s << "warning: mesh or collision chunk missing\n";
		if (world.header.features_required & kFeatureCurveSource)
			s << "warning: curve source feature is marked required; V1 only requires tessellated meshes\n";
		summary = s.str();
		return true;
	}

	bool ClipTriangleToCell(const double tri[3][3], const CellGrid &grid, int32_t gx, int32_t gy, int32_t gz,
		std::vector<std::array<std::array<double, 3>, 3>> &out_triangles, double epsilon)
	{
		out_triangles.clear();
		int64_t origin[3] = {};
		if (!grid.OriginForIndex(gx, gy, gz, origin))
			return false;
		const double size = double(grid.cell_size);
		const double mins[3] = { double(origin[0]), double(origin[1]), double(origin[2]) };
		const double maxs[3] = { mins[0] + size, mins[1] + size, mins[2] + size };
		std::vector<std::array<double, 3>> poly;
		poly.push_back({ tri[0][0], tri[0][1], tri[0][2] });
		poly.push_back({ tri[1][0], tri[1][1], tri[1][2] });
		poly.push_back({ tri[2][0], tri[2][1], tri[2][2] });
		for (int axis = 0; axis < 3; ++axis)
		{
			for (int side = 0; side < 2; ++side)
			{
				const bool lower = side == 0;
				const double bound = lower ? mins[axis] : maxs[axis];
				auto inside = [&](const std::array<double, 3> &p) -> bool
				{
					return lower ? (p[axis] >= bound - epsilon) : (p[axis] <= bound + epsilon);
				};
				std::vector<std::array<double, 3>> next;
				if (poly.empty()) break;
				for (size_t i = 0; i < poly.size(); ++i)
				{
					const auto &a = poly[i];
					const auto &b = poly[(i + 1) % poly.size()];
					const bool ina = inside(a), inb = inside(b);
					if (ina) next.push_back(a);
					if (ina != inb)
					{
						const double da = b[axis] - a[axis];
						double t = 0.0;
						if (std::fabs(da) > 1e-18)
							t = (bound - a[axis]) / da;
						t = std::max(0.0, std::min(1.0, t));
						std::array<double, 3> ip = { a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t };
						ip[axis] = bound;
						next.push_back(ip);
					}
				}
				poly.swap(next);
				if (poly.size() < 3) { out_triangles.clear(); return true; }
			}
		}
		if (poly.size() < 3)
			return true;
		auto area = [](const std::array<double, 3> &a, const std::array<double, 3> &b, const std::array<double, 3> &c) -> double
		{
			const double ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
			const double vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
			const double cx = uy * vz - uz * vy, cy = uz * vx - ux * vz, cz = ux * vy - uy * vx;
			return 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
		};
		for (size_t i = 1; i + 1 < poly.size(); ++i)
		{
			if (area(poly[0], poly[i], poly[i + 1]) > 1e-6)
				out_triangles.push_back({ poly[0], poly[i], poly[i + 1] });
		}
		return true;
	}

	namespace
	{
		double Bernstein(int n, int i, double t)
		{
			if (i < 0 || i > n) return 0.0;
			double binom = 1.0;
			for (int k = 1; k <= i; ++k)
				binom = binom * double(n - k + 1) / double(k);
			return binom * std::pow(t, double(i)) * std::pow(1.0 - t, double(n - i));
		}

		void EvalBezier(const Patch &patch, double u, double v, double out[3], double uv_out[2], bool deriv_u, double du_out[3], double dv_out[3])
		{
			const int nu = int(patch.u_count) - 1, nv = int(patch.v_count) - 1;
			out[0] = out[1] = out[2] = 0.0;
			if (uv_out) uv_out[0] = uv_out[1] = 0.0;
			for (int i = 0; i <= nu; ++i)
			{
				const double bu = Bernstein(nu, i, u);
				for (int j = 0; j <= nv; ++j)
				{
					const double b = bu * Bernstein(nv, j, v);
					const size_t idx = (size_t(j) * patch.u_count + size_t(i)) * 3;
					out[0] += b * patch.control_points[idx + 0];
					out[1] += b * patch.control_points[idx + 1];
					out[2] += b * patch.control_points[idx + 2];
				}
			}
			if (uv_out && patch.has_control_uvs)
			{
				for (int i = 0; i <= nu; ++i)
				{
					const double bu = Bernstein(nu, i, u);
					for (int j = 0; j <= nv; ++j)
					{
						const double b = bu * Bernstein(nv, j, v);
						const size_t idx = (size_t(j) * patch.u_count + size_t(i)) * 2;
						uv_out[0] += float(b * patch.control_uvs[idx + 0]);
						uv_out[1] += float(b * patch.control_uvs[idx + 1]);
					}
				}
			}
			// Partial derivatives via degree-reduced control meshes.
			if (deriv_u && nu > 0)
			{
				du_out[0] = du_out[1] = du_out[2] = 0.0;
				for (int i = 0; i < nu; ++i)
				{
					const double bu = Bernstein(nu - 1, i, u);
					for (int j = 0; j <= nv; ++j)
					{
						const double b = bu * Bernstein(nv, j, v) * double(nu);
						const size_t a = (size_t(j) * patch.u_count + size_t(i)) * 3;
						const size_t c = (size_t(j) * patch.u_count + size_t(i + 1)) * 3;
						for (int k = 0; k < 3; ++k)
							du_out[k] += b * (patch.control_points[c + k] - patch.control_points[a + k]);
					}
				}
			}
			else if (deriv_u)
			{
				du_out[0] = du_out[1] = du_out[2] = 0.0;
			}
			if (deriv_u && nv > 0)
			{
				dv_out[0] = dv_out[1] = dv_out[2] = 0.0;
				for (int i = 0; i <= nu; ++i)
				{
					const double bu = Bernstein(nu, i, u);
					for (int j = 0; j < nv; ++j)
					{
						const double b = bu * Bernstein(nv - 1, j, v) * double(nv);
						const size_t a = (size_t(j) * patch.u_count + size_t(i)) * 3;
						const size_t c = (size_t(j + 1) * patch.u_count + size_t(i)) * 3;
						for (int k = 0; k < 3; ++k)
							dv_out[k] += b * (patch.control_points[c + k] - patch.control_points[a + k]);
					}
				}
			}
			else if (deriv_u)
			{
				dv_out[0] = dv_out[1] = dv_out[2] = 0.0;
			}
		}
	}

	bool TessellateBezierPatch(const Patch &patch, std::vector<Vertex> &vertices, std::vector<uint32_t> &indices, std::string &error)
	{
		vertices.clear();
		indices.clear();
		if (patch.kind != 1 || patch.u_count < 2 || patch.v_count < 2
			|| patch.u_count > kMaxPatchAxis || patch.v_count > kMaxPatchAxis)
			return SetError(error, "invalid Bezier patch dimensions");
		const size_t count = size_t(patch.u_count) * patch.v_count;
		if (patch.control_points.size() != count * 3
			|| (patch.has_control_uvs && patch.control_uvs.size() != count * 2))
			return SetError(error, "patch control arrays mismatch");
		double bmin[3] = { 1e300, 1e300, 1e300 }, bmax[3] = { -1e300, -1e300, -1e300 };
		for (size_t i = 0; i < count; ++i)
		{
			for (int a = 0; a < 3; ++a)
			{
				const double v = patch.control_points[i * 3 + a];
				if (!IsFinite(v)) return SetError(error, "non-finite patch control point");
				bmin[a] = std::min(bmin[a], v);
				bmax[a] = std::max(bmax[a], v);
			}
		}
		const double diag = std::sqrt((bmax[0] - bmin[0]) * (bmax[0] - bmin[0])
			+ (bmax[1] - bmin[1]) * (bmax[1] - bmin[1]) + (bmax[2] - bmin[2]) * (bmax[2] - bmin[2]));
		const double tol = std::max(double(patch.tolerance), 1e-4);
		int segments = int(std::ceil(std::sqrt(diag / tol)));
		segments = std::max(2, std::min(64, segments));
		vertices.resize(size_t(segments + 1) * size_t(segments + 1));
		for (int iv = 0; iv <= segments; ++iv)
		{
			const double v = double(iv) / double(segments);
			for (int iu = 0; iu <= segments; ++iu)
			{
				const double u = double(iu) / double(segments);
				double p[3], du[3], dv[3], uv[2] = { u, v };
				EvalBezier(patch, u, v, p, uv, true, du, dv);
				if (!patch.has_control_uvs)
				{
					uv[0] = u;
					uv[1] = v;
				}
				double n[3] = { du[1] * dv[2] - du[2] * dv[1], du[2] * dv[0] - du[0] * dv[2], du[0] * dv[1] - du[1] * dv[0] };
				double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
				if (len < 1e-12) { n[0] = 0; n[1] = 0; n[2] = 1; len = 1; }
				Vertex &vt = vertices[size_t(iv) * size_t(segments + 1) + size_t(iu)];
				vt.position[0] = float(p[0]); vt.position[1] = float(p[1]); vt.position[2] = float(p[2]);
				vt.normal[0] = float(n[0] / len); vt.normal[1] = float(n[1] / len); vt.normal[2] = float(n[2] / len);
				vt.uv[0] = uv[0]; vt.uv[1] = uv[1];
			}
		}
		for (int iv = 0; iv < segments; ++iv)
		{
			for (int iu = 0; iu < segments; ++iu)
			{
				const uint32_t a = uint32_t(iv * (segments + 1) + iu);
				const uint32_t b = a + 1;
				const uint32_t c = a + uint32_t(segments + 1);
				const uint32_t d = c + 1;
				indices.push_back(a); indices.push_back(c); indices.push_back(b);
				indices.push_back(b); indices.push_back(c); indices.push_back(d);
			}
		}
		return true;
	}

	bool TraceWorld(const World &world, const double start[3], const double end[3], TraceResult &result, std::string &error)
	{
		if (!IsFinite3(start) || !IsFinite3(end))
			return SetError(error, "non-finite trace endpoints");
		result = TraceResult();
		double best = 1.0;
		for (const CollisionShape &shape : world.collision_shapes)
		{
			const Cell *cell = nullptr;
			if (!FindCell(world.cells, shape.cell_id, &cell))
				continue;
			const double ox = cell ? double(cell->origin[0]) : 0.0;
			const double oy = cell ? double(cell->origin[1]) : 0.0;
			const double oz = cell ? double(cell->origin[2]) : 0.0;
			auto pointAt = [&](uint32_t idx, double out[3]) -> bool
			{
				if (idx * 3 + 2 >= shape.vertices.size()) return false;
				out[0] = ox + double(shape.vertices[idx * 3 + 0]);
				out[1] = oy + double(shape.vertices[idx * 3 + 1]);
				out[2] = oz + double(shape.vertices[idx * 3 + 2]);
				return true;
			};
			if (shape.kind == kCollisionTriangleMesh)
			{
				for (size_t i = 0; i + 2 < shape.indices.size(); i += 3)
				{
					double v0[3], v1[3], v2[3];
					if (!pointAt(shape.indices[i], v0) || !pointAt(shape.indices[i + 1], v1) || !pointAt(shape.indices[i + 2], v2))
						return SetError(error, "invalid collision index");
					const double dir[3] = { end[0] - start[0], end[1] - start[1], end[2] - start[2] };
					const double e1[3] = { v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2] };
					const double e2[3] = { v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2] };
					const double pvec[3] = { dir[1] * e2[2] - dir[2] * e2[1], dir[2] * e2[0] - dir[0] * e2[2], dir[0] * e2[1] - dir[1] * e2[0] };
					const double det = e1[0] * pvec[0] + e1[1] * pvec[1] + e1[2] * pvec[2];
					if (std::fabs(det) < 1e-12) continue;
					const double inv = 1.0 / det;
					const double tvec[3] = { start[0] - v0[0], start[1] - v0[1], start[2] - v0[2] };
					const double u = (tvec[0] * pvec[0] + tvec[1] * pvec[1] + tvec[2] * pvec[2]) * inv;
					if (u < -1e-9 || u > 1.0 + 1e-9) continue;
					const double qvec[3] = { tvec[1] * e1[2] - tvec[2] * e1[1], tvec[2] * e1[0] - tvec[0] * e1[2], tvec[0] * e1[1] - tvec[1] * e1[0] };
					const double v = (dir[0] * qvec[0] + dir[1] * qvec[1] + dir[2] * qvec[2]) * inv;
					if (v < -1e-9 || u + v > 1.0 + 1e-9) continue;
					const double t = (e2[0] * qvec[0] + e2[1] * qvec[1] + e2[2] * qvec[2]) * inv;
					if (t >= -1e-9 && t < best)
					{
						best = std::max(0.0, t);
						result.hit = true;
						result.fraction = best;
						result.point[0] = start[0] + dir[0] * best;
						result.point[1] = start[1] + dir[1] * best;
						result.point[2] = start[2] + dir[2] * best;
						double n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
						double nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
						if (nl > 1e-12) { result.normal[0] = n[0] / nl; result.normal[1] = n[1] / nl; result.normal[2] = n[2] / nl; }
						result.cell_id = shape.cell_id;
						result.owner_id = shape.owner_id;
						result.material_id = shape.material_id;
					}
				}
			}
		}
		return true;
	}

	bool EncodeNetworkOrigin(const CellGrid &grid, const double world[3], NetworkOrigin &out, std::string &error)
	{
		int32_t idx[3] = {};
		if (!grid.IndexForPoint(world, idx))
			return SetError(error, "point outside PXWM cell grid/int32 range");
		for (int a = 0; a < 3; ++a)
		{
			if (idx[a] < std::numeric_limits<int16_t>::min() || idx[a] > std::numeric_limits<int16_t>::max())
				return SetError(error, "cell grid index does not fit network int16 field");
			out.grid[a] = int16_t(idx[a]);
		}
		int64_t origin[3] = {};
		if (!grid.OriginForIndex(idx[0], idx[1], idx[2], origin))
			return SetError(error, "cell origin overflow");
		for (int a = 0; a < 3; ++a)
		{
			const double center = double(origin[a]) + double(grid.cell_size) * 0.5;
			double q = std::round((world[a] - center) * 8.0);
			if (q < double(std::numeric_limits<int16_t>::min()) || q > double(std::numeric_limits<int16_t>::max()))
				return SetError(error, "local network coordinate exceeds int16 1/8-unit range");
			out.local[a] = int16_t(q);
		}
		error.clear();
		return true;
	}

	bool DecodeNetworkOrigin(const CellGrid &grid, const NetworkOrigin &in, double world[3], std::string &error)
	{
		int64_t origin[3] = {};
		if (!grid.OriginForIndex(in.grid[0], in.grid[1], in.grid[2], origin))
			return SetError(error, "network cell origin overflow");
		for (int a = 0; a < 3; ++a)
		{
			const double center = double(origin[a]) + double(grid.cell_size) * 0.5;
			world[a] = center + double(in.local[a]) / 8.0;
		}
		error.clear();
		return true;
	}
}
