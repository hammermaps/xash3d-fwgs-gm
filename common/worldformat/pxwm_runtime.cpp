/*
 * PrimeXT World Map (PXWM) runtime prototype.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "pxwm_runtime.h"
#include "spherical_harmonics.h"
#include <map>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>

namespace pxwm
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;
		constexpr double kClipEpsilon = 1e-4;

		bool SetError(std::string &error, const std::string &message)
		{
			error = message;
			return false;
		}

		bool IsFinite(double v)
		{
			return std::isfinite(v);
		}

		bool IsFinite3(const double v[3])
		{
			return IsFinite(v[0]) && IsFinite(v[1]) && IsFinite(v[2]);
		}

		bool ValidCellSize(uint32_t cell_size)
		{
			return cell_size >= 1024 && cell_size <= 32768 && (cell_size & (cell_size - 1)) == 0;
		}

		std::string Upper(const std::string &s)
		{
			std::string out = s;
			for (char &c : out)
				if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
			return out;
		}

		void MaterialColor(const World &world, uint32_t material_id, double rgb[3])
		{
			rgb[0] = 0.55; rgb[1] = 0.55; rgb[2] = 0.55;
			for (const Material &mat : world.materials)
			{
				if (mat.id != material_id)
					continue;
				const std::string name = Upper(mat.name);
				if (name.find("ACCENT") != std::string::npos || name.find("BLUE") != std::string::npos)
				{
					rgb[0] = 0.18; rgb[1] = 0.43; rgb[2] = 0.95;
				}
				else if (name.find("CONCRETE") != std::string::npos || name.find("STONE") != std::string::npos)
				{
					rgb[0] = 0.62; rgb[1] = 0.60; rgb[2] = 0.56;
				}
				else
				{
					const double h = std::fmod(double(material_id) * 0.61803398875, 1.0);
					rgb[0] = 0.35 + 0.35 * std::fabs(std::sin(h * 2.0 * kPi));
					rgb[1] = 0.35 + 0.35 * std::fabs(std::sin((h + 0.33) * 2.0 * kPi));
					rgb[2] = 0.35 + 0.35 * std::fabs(std::sin((h + 0.66) * 2.0 * kPi));
				}
				break;
			}
		}

		struct RuntimeLight
		{
			double origin[3] = { 0, 0, 0 };
			double color[3] = { 1, 1, 1 };
			double intensity = 1.0;
			double radius = 512.0;
		};

		void AddLight(const double origin[3], const double color[3], double intensity, double radius,
			std::vector<RuntimeLight> &lights)
		{
			if (!IsFinite3(origin) || !IsFinite3(color) || !IsFinite(intensity) || !IsFinite(radius))
				return;
			RuntimeLight l;
			for (int a = 0; a < 3; ++a)
			{
				l.origin[a] = origin[a];
				l.color[a] = color[a];
			}
			l.intensity = intensity;
			l.radius = radius;
			lights.push_back(l);
		}

		void CollectLights(const World &world, std::vector<RuntimeLight> &lights)
		{
			for (const Light &light : world.lights)
			{
				const double color[3] = { double(light.color[0]), double(light.color[1]), double(light.color[2]) };
				AddLight(light.origin, color, double(light.intensity), double(light.radius), lights);
			}
			for (const Entity &ent : world.entities)
			{
				const std::string cls = Upper(ent.classname);
				if (cls.find("LIGHT") == std::string::npos)
					continue;
				// Compilers may mirror light entities into WLGT; do not double-light
				// the same source position twice.
				bool duplicate = false;
				for (const Light &wl : world.lights)
				{
					if (std::fabs(wl.origin[0] - ent.origin[0]) < 1e-3
						&& std::fabs(wl.origin[1] - ent.origin[1]) < 1e-3
						&& std::fabs(wl.origin[2] - ent.origin[2]) < 1e-3)
					{
						duplicate = true;
						break;
					}
				}
				if (duplicate)
					continue;
				double color[3] = { 1.0, 1.0, 1.0 };
				double intensity = 1.0;
				double radius = 512.0;
				for (const auto &kv : ent.keyvalues)
				{
					const std::string key = Upper(kv.first);
					if (key == "_LIGHT" || key == "LIGHT" || key == "COLOR")
					{
						double r = 255, g = 255, b = 255;
						if (std::sscanf(kv.second.c_str(), "%lf %lf %lf", &r, &g, &b) == 3)
						{
							color[0] = r / 255.0;
							color[1] = g / 255.0;
							color[2] = b / 255.0;
						}
					}
					else if (key == "INTENSITY" || key == "_INTENSITY")
					{
						double v = std::atof(kv.second.c_str());
						if (IsFinite(v) && v >= 0) intensity = v;
					}
					else if (key == "RADIUS" || key == "_RADIUS" || key == "DISTANCE")
					{
						double v = std::atof(kv.second.c_str());
						if (IsFinite(v) && v > 0) radius = v;
					}
				}
				AddLight(ent.origin, color, intensity, radius, lights);
			}
		}

		struct LightmapSample
		{
			const LightmapPage *page = nullptr;
			const LightmapBinding *binding = nullptr;
		};

		LightmapSample FindLightmap(const World &world,
			const std::unordered_map<uint64_t, std::vector<const LightmapBinding *>> &bindings_by_cell,
			uint64_t cell_id, uint32_t material_id, uint64_t owner_id)
		{
			LightmapSample result;
			auto it = bindings_by_cell.find(cell_id);
			if (it == bindings_by_cell.end()) return result;
			for (const LightmapBinding *binding : it->second)
			{
				if (!binding) continue;
				if (binding->material_id != 0 && binding->material_id != material_id) continue;
				if (binding->owner_id != 0 && binding->owner_id != owner_id) continue;
				for (const LightmapPage &candidate : world.lightmap_pages)
				{
					if (candidate.cell_id != cell_id || candidate.local_index != binding->page_index) continue;
					if (candidate.width == 0 || candidate.height == 0) break;
					if (candidate.format != kLightmapFormatLdrRgb8 && candidate.format != kLightmapFormatHdrRgb16f) break;
					const size_t bytes_per_pixel = candidate.format == kLightmapFormatHdrRgb16f ? 6u : 3u;
					if (candidate.data.size() != size_t(candidate.width) * size_t(candidate.height) * bytes_per_pixel) break;
					result.page = &candidate;
					result.binding = binding;
					return result;
				}
			}
			return result;
		}

		void SampleLightmapTexel(const LightmapSample &lm, float u, float v, double out_rgb[3])
		{
			if (!lm.page || !lm.binding) return;
			const LightmapPage &page = *lm.page;
			const LightmapBinding &binding = *lm.binding;
			const float du = binding.uv_max[0] - binding.uv_min[0];
			const float dv = binding.uv_max[1] - binding.uv_min[1];
			float nu = du > 1e-20f ? (u - binding.uv_min[0]) / du : 0.0f;
			float nv = dv > 1e-20f ? (v - binding.uv_min[1]) / dv : 0.0f;
			nu = std::max(0.0f, std::min(1.0f, nu));
			nv = std::max(0.0f, std::min(1.0f, nv));
			const uint32_t x = std::min(page.width - 1, uint32_t(nu * float(page.width)));
			const uint32_t y = std::min(page.height - 1, uint32_t(nv * float(page.height)));
			const size_t pixel = size_t(y) * size_t(page.width) + size_t(x);
			if (page.format == kLightmapFormatHdrRgb16f)
			{
				for (int a = 0; a < 3; ++a)
				{
					const size_t offset = pixel * 6u + size_t(a) * 2u;
					const uint16_t half = uint16_t(page.data[offset] | (uint16_t(page.data[offset + 1]) << 8));
					out_rgb[a] = double(DecodeLightmapHalf(half));
				}
				return;
			}
			const size_t offset = pixel * 3u;
			for (int a = 0; a < 3; ++a)
				out_rgb[a] = double(page.data[offset + size_t(a)]) / 255.0;
		}

		double Shade(const double world_pos[3], const double normal[3], const double base_rgb[3],
			const std::vector<RuntimeLight> &lights, const std::vector<const LightProbe *> *probes,
			double out_rgb[3])
		{
			double rgb[3] = { base_rgb[0] * 0.28, base_rgb[1] * 0.28, base_rgb[2] * 0.28 };
			// Fixed fill light so surfaces hidden from point lights remain readable.
			const double fill_dir[3] = { 0.32, -0.28, 0.90 };
			const double fill_dot = std::fabs(normal[0] * fill_dir[0] + normal[1] * fill_dir[1] + normal[2] * fill_dir[2]);
			for (int a = 0; a < 3; ++a)
				rgb[a] += base_rgb[a] * 0.32 * fill_dot;
			for (const RuntimeLight &light : lights)
			{
				const double dx = light.origin[0] - world_pos[0];
				const double dy = light.origin[1] - world_pos[1];
				const double dz = light.origin[2] - world_pos[2];
				const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
				if (dist > light.radius)
					continue;
				const double atten = (1.0 - dist / light.radius) * light.intensity;
				if (atten <= 0.0)
					continue;
				double nx = 0, ny = 0, nz = 0;
				if (dist > 1e-9) { nx = dx / dist; ny = dy / dist; nz = dz / dist; }
				const double ndotl = std::fabs(normal[0] * nx + normal[1] * ny + normal[2] * nz);
				const double factor = atten * (0.15 + 0.85 * ndotl);
				for (int a = 0; a < 3; ++a)
					rgb[a] += base_rgb[a] * light.color[a] * factor;
			}
			if (probes)
			{
				float n[3] = { float(normal[0]), float(normal[1]), float(normal[2]) };
				for (const LightProbe *probe : *probes)
				{
					if (!probe) continue;
					SphericalHarmonics::RGB sh;
					for (int band = 0; band < 9; ++band)
						for (int channel = 0; channel < 3; ++channel)
							sh.c[band][channel] = probe->sh[band][channel];
					float irr[3] = {};
					sh.Irradiance(n, irr);
					for (int a = 0; a < 3; ++a)
						rgb[a] += base_rgb[a] * double(irr[a]) * 0.35;
				}
			}
			double max_c = 0.0;
			for (int a = 0; a < 3; ++a) max_c = std::max(max_c, rgb[a]);
			// Soft shoulder to keep bright static lights visible without clipping hard.
			const double scale = max_c > 1.0 ? (1.0 / max_c) : 1.0;
			for (int a = 0; a < 3; ++a)
				out_rgb[a] = std::max(0.0, std::min(1.0, rgb[a] * scale));
			return out_rgb[0] + out_rgb[1] + out_rgb[2];
		}

		struct ClipPoint
		{
			double p[3];
			float uv[2] = { 0, 0 };
		};

		bool ClipNear(const ClipPoint in[3], double near_z, ClipPoint out[4], int &out_count)
		{
			out_count = 0;
			ClipPoint input[4];
			for (int i = 0; i < 3; ++i) input[i] = in[i];
			int count = 3;
			auto inside = [&](const ClipPoint &p) { return p.p[2] >= near_z; };
			for (int i = 0; i < count; ++i)
			{
				const ClipPoint &a = input[i];
				const ClipPoint &b = input[(i + 1) % count];
				const bool ina = inside(a), inb = inside(b);
				if (ina)
					out[out_count++] = a;
				if (ina != inb)
				{
					const double dz = b.p[2] - a.p[2];
					double t = std::fabs(dz) > 1e-18 ? (near_z - a.p[2]) / dz : 0.0;
					t = std::max(0.0, std::min(1.0, t));
					ClipPoint p;
					for (int k = 0; k < 3; ++k) p.p[k] = a.p[k] + (b.p[k] - a.p[k]) * t;
					p.p[2] = near_z;
					for (int k = 0; k < 2; ++k) p.uv[k] = a.uv[k] + (b.uv[k] - a.uv[k]) * float(t);
					out[out_count++] = p;
				}
			}
			return out_count >= 3;
		}

		void RasterizeTriangle(const ClipPoint &a, const ClipPoint &b, const ClipPoint &c,
			const double color[3], const double base_rgb[3], const double dynamic_rgb[3],
			const LightmapSample &lightmap, const RenderCamera &camera, RenderTarget &target, std::vector<double> &zbuf,
			RenderStats &stats, double focal, uint64_t &writes)
		{
			const double cx = double(camera.width) * 0.5;
			const double cy = double(camera.height) * 0.5;
			auto project = [&](const ClipPoint &p, double &sx, double &sy, double &invz)
			{
				invz = 1.0 / p.p[2];
				sx = cx + p.p[0] * focal * invz;
				sy = cy - p.p[1] * focal * invz;
			};
			double x0, y0, z0, x1, y1, z1, x2, y2, z2;
			project(a, x0, y0, z0);
			project(b, x1, y1, z1);
			project(c, x2, y2, z2);
			const double area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
			if (std::fabs(area) < 1e-12)
				return;
			const double min_x = std::min(x0, std::min(x1, x2));
			const double max_x = std::max(x0, std::max(x1, x2));
			const double min_y = std::min(y0, std::min(y1, y2));
			const double max_y = std::max(y0, std::max(y1, y2));
			int ix0 = std::max(0, int(std::floor(min_x)));
			int ix1 = std::min(camera.width - 1, int(std::ceil(max_x)));
			int iy0 = std::max(0, int(std::floor(min_y)));
			int iy1 = std::min(camera.height - 1, int(std::ceil(max_y)));
			if (ix0 > ix1 || iy0 > iy1)
				return;
			const double inv_area = 1.0 / area;
			const bool has_lm = lightmap.page && lightmap.binding;
			bool any = false;
			for (int y = iy0; y <= iy1; ++y)
			{
				const double py = double(y) + 0.5;
				for (int x = ix0; x <= ix1; ++x)
				{
					const double px = double(x) + 0.5;
					const double w0 = ((x1 - px) * (y2 - py) - (y1 - py) * (x2 - px)) * inv_area;
					const double w1 = ((x2 - px) * (y0 - py) - (y2 - py) * (x0 - px)) * inv_area;
					const double w2 = 1.0 - w0 - w1;
					if (w0 < -kClipEpsilon || w1 < -kClipEpsilon || w2 < -kClipEpsilon)
						continue;
					const double invz = w0 * z0 + w1 * z1 + w2 * z2;
					const size_t idx = size_t(y) * size_t(camera.width) + size_t(x);
					if (invz <= zbuf[idx])
						continue;
					zbuf[idx] = invz;
					const size_t off = idx * 3;
					double pixel[3] = { color[0], color[1], color[2] };
					if (has_lm)
					{
						const double wsum = invz;
						float u = 0.0f, v = 0.0f;
						if (std::fabs(wsum) > 1e-18)
						{
							u = float((w0 * double(a.uv[0]) * z0 + w1 * double(b.uv[0]) * z1 + w2 * double(c.uv[0]) * z2) / wsum);
							v = float((w0 * double(a.uv[1]) * z0 + w1 * double(b.uv[1]) * z1 + w2 * double(c.uv[1]) * z2) / wsum);
						}
						double lm_rgb[3] = { 0, 0, 0 };
						SampleLightmapTexel(lightmap, u, v, lm_rgb);
						for (int k = 0; k < 3; ++k)
							pixel[k] = dynamic_rgb[k] * 0.35 + base_rgb[k] * lm_rgb[k] * 0.65;
					}
					target.rgb[off + 0] = uint8_t(std::max(0.0, std::min(255.0, std::round(pixel[0] * 255.0))));
					target.rgb[off + 1] = uint8_t(std::max(0.0, std::min(255.0, std::round(pixel[1] * 255.0))));
					target.rgb[off + 2] = uint8_t(std::max(0.0, std::min(255.0, std::round(pixel[2] * 255.0))));
					++writes;
					any = true;
				}
			}
			if (any)
				stats.triangles_rasterized++;
		}

		void TransformPoint(const double rel[3], const double forward[3], const double right[3],
			const double up[3], ClipPoint &out)
		{
			out.p[0] = rel[0] * right[0] + rel[1] * right[1] + rel[2] * right[2];
			out.p[1] = rel[0] * up[0] + rel[1] * up[1] + rel[2] * up[2];
			out.p[2] = rel[0] * forward[0] + rel[1] * forward[1] + rel[2] * forward[2];
		}
	}

	bool RuntimeWorld::BuildIndex(std::string &error)
	{
		if (!ValidCellSize(m_world.info.cell_size))
			return SetError(error, "runtime: invalid cell size");
		m_grid.cell_size = m_world.info.cell_size;
		for (int a = 0; a < 3; ++a) m_grid.origin[a] = m_world.info.grid_origin[a];
		m_cell_index.clear();
		for (size_t i = 0; i < m_world.cells.size(); ++i)
		{
			if (!m_cell_index.emplace(m_world.cells[i].id, i).second)
				return SetError(error, "runtime: duplicate cell id");
		}
		m_stats = RuntimeStats();
		m_stats.cells = uint32_t(m_world.cells.size());
		m_stats.materials = uint32_t(m_world.materials.size());
		m_stats.entities = uint32_t(m_world.entities.size());
		m_stats.meshes = uint32_t(m_world.meshes.size());
		m_stats.collision_shapes = uint32_t(m_world.collision_shapes.size());
		m_stats.patches = uint32_t(m_world.patches.size());
		m_stats.lights = uint32_t(m_world.lights.size());
		m_stats.unknown_optional_chunks = uint32_t(m_world.unknown_chunks.size());
		for (const Mesh &mesh : m_world.meshes)
		{
			if (mesh.indices.size() / 3 > std::numeric_limits<uint32_t>::max() - m_stats.render_triangles)
				return SetError(error, "runtime: render triangle count overflow");
			m_stats.render_triangles += uint32_t(mesh.indices.size() / 3);
		}
		for (const CollisionShape &shape : m_world.collision_shapes)
		{
			if (shape.indices.size() / 3 > std::numeric_limits<uint32_t>::max() - m_stats.collision_triangles)
				return SetError(error, "runtime: collision triangle count overflow");
			m_stats.collision_triangles += uint32_t(shape.indices.size() / 3);
		}
		m_visibility.clear();
		for (const CellVisibility &cv : m_world.visibility)
			m_visibility.emplace(cv.cell_id, cv.visible_cells);
		m_probes.clear();
		for (const LightProbe &p : m_world.light_probes)
			m_probes[p.cell_id].push_back(&p);
		m_lightmaps.clear();
		for (const LightmapBinding &b : m_world.lightmap_bindings)
			m_lightmaps[b.cell_id].push_back(&b);
		// Tessellate Bezier patch sources once into cell-local render meshes.
		// The compiler may still emit a GEOM approximation for collision or
		// legacy renderers; the reference renderer owns source tessellation.
		m_patch_meshes.clear();
		for (const Patch &patch : m_world.patches)
		{
			std::vector<Vertex> world_vertices;
			std::vector<uint32_t> indices;
			std::string patch_error;
			if (!TessellateBezierPatch(patch, world_vertices, indices, patch_error))
				return SetError(error, "runtime: patch tessellation failed: " + patch_error);
			const Cell *cell = nullptr;
			if (!FindCell(patch.cell_id, &cell))
				return SetError(error, "runtime: patch references unknown cell");
			const double origin[3] = { cell ? double(cell->origin[0]) : 0.0,
				cell ? double(cell->origin[1]) : 0.0, cell ? double(cell->origin[2]) : 0.0 };
			Mesh mesh;
			mesh.cell_id = patch.cell_id;
			mesh.owner_id = patch.owner_id;
			mesh.vertices.reserve(world_vertices.size());
			for (const Vertex &src : world_vertices)
			{
				Vertex v = src;
				for (int a = 0; a < 3; ++a)
					v.position[a] = float(double(src.position[a]) - origin[a]);
				mesh.vertices.push_back(v);
			}
			mesh.indices = std::move(indices);
			Submesh sub;
			sub.material_id = patch.material_id;
			sub.first_index = 0;
			sub.index_count = uint32_t(mesh.indices.size());
			for (int a = 0; a < 3; ++a)
			{
				sub.bounds_min[a] = 1e30f;
				sub.bounds_max[a] = -1e30f;
			}
			for (const Vertex &v : mesh.vertices)
			{
				for (int a = 0; a < 3; ++a)
				{
					sub.bounds_min[a] = std::min(sub.bounds_min[a], v.position[a]);
					sub.bounds_max[a] = std::max(sub.bounds_max[a], v.position[a]);
				}
			}
			mesh.submeshes.push_back(sub);
			m_patch_meshes.push_back(std::move(mesh));
		}
		if (m_world.meshes.empty())
		{
			for (const Mesh &mesh : m_patch_meshes)
			{
				if (mesh.indices.size() / 3 > std::numeric_limits<uint32_t>::max() - m_stats.render_triangles)
					return SetError(error, "runtime: patch triangle count overflow");
				m_stats.render_triangles += uint32_t(mesh.indices.size() / 3);
			}
		}
		error.clear();
		return true;
	}

	bool RuntimeWorld::LoadFromBytes(const uint8_t *data, size_t size, std::string &error)
	{
		World parsed;
		if (!ParseBytes(data, size, parsed, error))
			return false;
		RuntimeWorld candidate;
		candidate.m_world = std::move(parsed);
		if (!candidate.BuildIndex(error))
			return false;
		*this = std::move(candidate);
		error.clear();
		return true;
	}

	bool RuntimeWorld::LoadFromFile(const std::string &path, std::string &error)
	{
		World parsed;
		if (!ParseFile(path, parsed, error))
			return false;
		RuntimeWorld candidate;
		candidate.m_world = std::move(parsed);
		if (!candidate.BuildIndex(error))
			return false;
		*this = std::move(candidate);
		error.clear();
		return true;
	}

	bool RuntimeWorld::FindCell(uint64_t cell_id, const Cell **out) const
	{
		if (cell_id == kGlobalCellId)
		{
			if (out) *out = nullptr;
			return true;
		}
		auto it = m_cell_index.find(cell_id);
		if (it == m_cell_index.end())
			return false;
		if (out) *out = &m_world.cells[it->second];
		return true;
	}

	bool RuntimeWorld::CellForPoint(const double world[3], const Cell **out) const
	{
		int32_t idx[3] = {};
		if (!m_grid.IndexForPoint(world, idx))
			return false;
		uint64_t id = 0;
		if (!m_grid.IdForIndex(idx[0], idx[1], idx[2], id))
			return false;
		return FindCell(id, out);
	}

	bool RuntimeWorld::LocalToWorld(uint64_t cell_id, const float local[3], double world[3], std::string &error) const
	{
		const Cell *cell = nullptr;
		if (!FindCell(cell_id, &cell))
			return SetError(error, "runtime: unknown cell for local->world transform");
		for (int a = 0; a < 3; ++a)
			world[a] = (cell ? double(cell->origin[a]) : 0.0) + double(local[a]);
		error.clear();
		return true;
	}

	bool RuntimeWorld::WorldToLocal(uint64_t cell_id, const double world[3], float local[3], std::string &error) const
	{
		const Cell *cell = nullptr;
		if (!FindCell(cell_id, &cell))
			return SetError(error, "runtime: unknown cell for world->local transform");
		for (int a = 0; a < 3; ++a)
			local[a] = float(world[a] - (cell ? double(cell->origin[a]) : 0.0));
		error.clear();
		return true;
	}

	bool RuntimeWorld::TraceLine(const double start[3], const double end[3], TraceResult &result, std::string &error) const
	{
		return TraceWorld(m_world, start, end, result, error);
	}

	bool RuntimeWorld::Render(const RenderCamera &camera, RenderTarget &target, std::string &error) const
	{
		if (camera.width <= 0 || camera.height <= 0 || camera.width > 4096 || camera.height > 4096)
			return SetError(error, "runtime render: invalid target dimensions");
		if (!IsFinite(camera.fov_x) || camera.fov_x < 1.0 || camera.fov_x > 170.0)
			return SetError(error, "runtime render: invalid fov");
		if (!IsFinite(camera.near_z) || camera.near_z <= 0.0)
			return SetError(error, "runtime render: invalid near plane");
		if (!IsFinite3(camera.origin))
			return SetError(error, "runtime render: non-finite camera origin");
		int32_t cam_idx[3] = {};
		if (!m_grid.IndexForPoint(camera.origin, cam_idx))
			return SetError(error, "runtime render: camera outside cell grid");
		int64_t base[3] = {};
		if (!m_grid.OriginForIndex(cam_idx[0], cam_idx[1], cam_idx[2], base))
			return SetError(error, "runtime render: camera cell origin overflow");
		double cam_local[3] = {};
		for (int a = 0; a < 3; ++a) cam_local[a] = camera.origin[a] - double(base[a]);

		const double yaw = camera.yaw * kPi / 180.0;
		const double pitch = camera.pitch * kPi / 180.0;
		const double cp = std::cos(pitch), sp = std::sin(pitch);
		const double cy = std::cos(yaw), sy = std::sin(yaw);
		const double forward[3] = { cp * cy, cp * sy, sp };
		double right[3] = { sy, -cy, 0.0 };
		double rlen = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
		if (rlen < 1e-12) { right[0] = 0; right[1] = 1; right[2] = 0; rlen = 1; }
		for (int a = 0; a < 3; ++a) right[a] /= rlen;
		const double up[3] = {
			right[1] * forward[2] - right[2] * forward[1],
			right[2] * forward[0] - right[0] * forward[2],
			right[0] * forward[1] - right[1] * forward[0]
		};

		target.width = camera.width;
		target.height = camera.height;
		target.rgb.assign(size_t(camera.width) * size_t(camera.height) * 3, 0);
		for (size_t i = 0; i < size_t(camera.width) * size_t(camera.height); ++i)
		{
			target.rgb[i * 3 + 0] = 10;
			target.rgb[i * 3 + 1] = 12;
			target.rgb[i * 3 + 2] = 18;
		}
		target.stats = RenderStats();
		std::vector<double> zbuf(size_t(camera.width) * size_t(camera.height), 0.0);
		std::vector<RuntimeLight> lights;
		CollectLights(m_world, lights);
		const double focal = double(camera.width) * 0.5 / std::tan(camera.fov_x * kPi / 360.0);
		uint64_t pixel_writes = 0;

		// Track which cells contribute visible triangles.
		std::vector<bool> cell_touched(m_world.cells.size(), false);

		const std::vector<uint64_t> *visible_cells = nullptr;
		if (!m_visibility.empty())
		{
			uint64_t camera_cell_id = 0;
			if (m_grid.IdForIndex(cam_idx[0], cam_idx[1], cam_idx[2], camera_cell_id))
			{
				auto it = m_visibility.find(camera_cell_id);
				if (it != m_visibility.end())
					visible_cells = &it->second;
			}
		}
		auto cell_visible = [&](uint64_t cell_id) -> bool
		{
			if (!visible_cells)
				return true;
			return std::find(visible_cells->begin(), visible_cells->end(), cell_id) != visible_cells->end();
		};
		std::vector<const Mesh *> render_meshes;
		render_meshes.reserve(m_world.meshes.size() + m_patch_meshes.size());
		for (const Mesh &mesh : m_world.meshes)
			render_meshes.push_back(&mesh);
		// GEOM is the canonical V1 render representation. PATC tessellation is
		// the fallback/reference path for patch-only worlds; emitting both must
		// not double-rasterize the same surface.
		if (m_world.meshes.empty())
		{
			for (const Mesh &mesh : m_patch_meshes)
				render_meshes.push_back(&mesh);
		}
		for (const Mesh *mesh_ptr : render_meshes)
		{
			const Mesh &mesh = *mesh_ptr;
			if (!cell_visible(mesh.cell_id))
				continue;
			const Cell *cell = nullptr;
			if (!FindCell(mesh.cell_id, &cell))
				continue;
			const double origin[3] = { cell ? double(cell->origin[0]) : 0.0, cell ? double(cell->origin[1]) : 0.0, cell ? double(cell->origin[2]) : 0.0 };
			const std::vector<const LightProbe *> *mesh_probes = nullptr;
			auto probe_it = m_probes.find(mesh.cell_id);
			if (probe_it != m_probes.end())
				mesh_probes = &probe_it->second;
			for (size_t s = 0; s < mesh.submeshes.size(); ++s)
			{
				const Submesh &sm = mesh.submeshes[s];
				double base_rgb[3];
				MaterialColor(m_world, sm.material_id, base_rgb);
				for (uint32_t i = sm.first_index; i + 2 < sm.first_index + sm.index_count; i += 3)
				{
					const uint32_t ia = mesh.indices[i], ib = mesh.indices[i + 1], ic = mesh.indices[i + 2];
					if (ia >= mesh.vertices.size() || ib >= mesh.vertices.size() || ic >= mesh.vertices.size())
						continue;
					const Vertex &va = mesh.vertices[ia];
					const Vertex &vb = mesh.vertices[ib];
					const Vertex &vc = mesh.vertices[ic];
					target.stats.triangles_total++;
					target.stats.triangles_submitted++;
					double lp[3][3], wp[3][3];
					for (int k = 0; k < 3; ++k)
					{
						const Vertex &v = k == 0 ? va : (k == 1 ? vb : vc);
						for (int a = 0; a < 3; ++a)
						{
							lp[k][a] = double(v.position[a]);
							wp[k][a] = origin[a] + lp[k][a];
						}
					}
					const double e1[3] = { lp[1][0] - lp[0][0], lp[1][1] - lp[0][1], lp[1][2] - lp[0][2] };
					const double e2[3] = { lp[2][0] - lp[0][0], lp[2][1] - lp[0][1], lp[2][2] - lp[0][2] };
					double normal[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
					double nlen = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
					if (nlen < 1e-12)
						continue;
					for (int a = 0; a < 3; ++a) normal[a] /= nlen;
					double centroid[3] = {
						(wp[0][0] + wp[1][0] + wp[2][0]) / 3.0,
						(wp[0][1] + wp[1][1] + wp[2][1]) / 3.0,
						(wp[0][2] + wp[1][2] + wp[2][2]) / 3.0
					};
					double shaded[3];
					Shade(centroid, normal, base_rgb, lights, mesh_probes, shaded);
					const LightmapSample lightmap = FindLightmap(m_world, m_lightmaps, mesh.cell_id, sm.material_id, mesh.owner_id);

					ClipPoint cam_pts[3];
					for (int k = 0; k < 3; ++k)
					{
						const double rel[3] = {
							(origin[0] - double(base[0])) + lp[k][0] - cam_local[0],
							(origin[1] - double(base[1])) + lp[k][1] - cam_local[1],
							(origin[2] - double(base[2])) + lp[k][2] - cam_local[2]
						};
						TransformPoint(rel, forward, right, up, cam_pts[k]);
						const Vertex &cv = k == 0 ? va : (k == 1 ? vb : vc);
						cam_pts[k].uv[0] = cv.uv[0];
						cam_pts[k].uv[1] = cv.uv[1];
					}
					// Entirely behind the camera?
					if (cam_pts[0].p[2] < camera.near_z && cam_pts[1].p[2] < camera.near_z && cam_pts[2].p[2] < camera.near_z)
					{
						target.stats.triangles_culled++;
						continue;
					}
					ClipPoint poly[4];
					int count = 0;
					if (!ClipNear(cam_pts, camera.near_z, poly, count))
					{
						target.stats.triangles_culled++;
						continue;
					}
					for (int k = 1; k + 1 < count; ++k)
					{
						RasterizeTriangle(poly[0], poly[k], poly[k + 1], shaded, base_rgb, shaded, lightmap,
							camera, target, zbuf, target.stats, focal, pixel_writes);
					}
					if (!cell_touched.empty() && cell)
					{
						auto it = m_cell_index.find(mesh.cell_id);
						if (it != m_cell_index.end()) cell_touched[it->second] = true;
					}
				}
			}
		}
		target.stats.pixels_covered = pixel_writes;
		for (bool touched : cell_touched)
			if (touched) target.stats.cells_touched++;
		error.clear();
		return true;
	}

	std::string RuntimeWorld::Describe() const
	{
		std::ostringstream s;
		s << "PXWM runtime: cells=" << m_stats.cells
			<< " meshes=" << m_stats.meshes
			<< " render_triangles=" << m_stats.render_triangles
			<< " collision_shapes=" << m_stats.collision_shapes
			<< " collision_triangles=" << m_stats.collision_triangles
			<< " entities=" << m_stats.entities
			<< " lights=" << m_stats.lights
			<< " patches=" << m_stats.patches
			<< " unknown_optional_chunks=" << m_stats.unknown_optional_chunks
			<< " cell_size=" << m_grid.cell_size << "\n";
		return s.str();
	}

	bool WritePpm(const RenderTarget &target, const std::string &path, std::string &error)
	{
		if (target.width <= 0 || target.height <= 0
			|| target.rgb.size() != size_t(target.width) * size_t(target.height) * 3)
			return SetError(error, "cannot write PPM: invalid render target");
		FILE *f = std::fopen(path.c_str(), "wb");
		if (!f)
			return SetError(error, "cannot open PPM output file: " + path);
		std::fprintf(f, "P6\n%d %d\n255\n", target.width, target.height);
		size_t written = std::fwrite(target.rgb.data(), 1, target.rgb.size(), f);
		bool ok = written == target.rgb.size() && std::fclose(f) == 0;
		if (!ok)
			return SetError(error, "failed to write PPM output file");
		error.clear();
		return true;
	}
}
