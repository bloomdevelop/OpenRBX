#include "FileMesh.h"

#include "util/ContentProvider.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace RBX::ViewNew {

bool FileMesh::loadFromMeshFile(const G3D::Vector3& scale, const MeshId meshFile)
{
	try {
		std::string filename;
		if (!ContentProvider::singleton().requestContentFile(meshFile, filename)) {
			return false;
		}

		LevelRef level = new Level(G3D::RenderDevice::TRIANGLES);
		levels.append(level);

		std::vector<unsigned int> verts;

		FILE* f = fopen(filename.c_str(), "r");
		if (!f) {
			return false;
		}
		const auto fail = [&]() {
			for (unsigned int vert : verts) {
				freeVertex(vert);
			}
			fclose(f);
			return false;
		};

		if (fscanf(f, "version 1.00\n") != 0) {
			// The literal match consumes no conversions on success; a
			// short read (EOF/garbage) also lands here via feof check below.
			if (feof(f) || ferror(f)) {
				return fail();
			}
		}
		int num_faces = 0;
		if (fscanf(f, "%d\n", &num_faces) != 1 || num_faces < 0 || num_faces > 10000000) {
			return fail();
		}

		for (int i = 0; i < num_faces; i++) {
			for (int v = 0; v < 3; v++) {
				float vx = 0, vy = 0, vz = 0;
				float nx = 0, ny = 0, nz = 0;
				float tu = 0, tv = 0, tw = 0;
				if (fscanf(f, "[%f,%f,%f][%f,%f,%f][%f,%f,%f]", &vx, &vy, &vz, &nx, &ny, &nz, &tu, &tv, &tw) != 9 ||
					!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vz) || !std::isfinite(nx) ||
					!std::isfinite(ny) || !std::isfinite(nz) || !std::isfinite(tu) || !std::isfinite(tv) ||
					!std::isfinite(tw)) {
					return fail();
				}

				G3D::Vector3 vertex(vx * 0.5, vy * 0.5, vz * 0.5);

				// Normals transform by the inverse-transpose of the scale,
				// then renormalize (raw file normals were copied verbatim).
				G3D::Vector3 normal(
					scale.x != 0.0f ? nx / scale.x : 0.0f,
					scale.y != 0.0f ? ny / scale.y : 0.0f,
					scale.z != 0.0f ? nz / scale.z : 0.0f
				);
				if (normal.length() > 1e-6f) {
					normal = normal.unit();
				}

				verts.push_back(allocVertex(scale * vertex, normal, G3D::Vector2(tu, 1 - tv), true));
			}

			// Negative-determinant scale mirrors winding; flip so faces stay front-facing.
			if (scale.x * scale.y * scale.z < 0.0f) {
				level->indexArray.append(allocVertex(verts[0], 1), allocVertex(verts[2], 1), allocVertex(verts[1], 1));
			}
			else {
				level->indexArray.append(allocVertex(verts[0], 1), allocVertex(verts[1], 1), allocVertex(verts[2], 1));
			}

			for (int j = 0; j < 3; j++) {
				freeVertex(verts[j]);
			}
			verts.clear();
		}

		fclose(f);
	}
	catch (...) {
		return false;
	}

	return true;
}

G3D::ReferenceCountedPointer<RenderNew::Mesh> FileMesh::create(const G3D::Vector3& scale, const MeshId meshFile)
{
	FileMesh* mesh = new FileMesh();
	G3D::ReferenceCountedPointer<RenderNew::Mesh> result = mesh;

	if (!mesh->loadFromMeshFile(scale, meshFile)) {
		return nullptr;
	}

	return result;
}

} // namespace RBX::ViewNew
