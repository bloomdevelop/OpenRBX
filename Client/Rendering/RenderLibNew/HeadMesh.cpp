#include "HeadMesh.h"

#include "QuadVolume.h"

#include <G3D/Vector2int16.h>
#include <algorithm>
#include <cmath>

namespace RBX::ViewNew {

class CylinderTransform
{
private:
	const float bevel;
	const int halfVertexCount;

public:
	CylinderTransform(float bevel, int vertexCount) : bevel(bevel), halfVertexCount((vertexCount + 1) / 2) {}

	void operator()(
		G3D::Vector3& vertex,
		G3D::Vector3& normal,
		G3D::Vector2& tex,
		const G3D::Vector3& radius,
		const G3D::Vector2int16& ivertex
	);
};

class EndcapTransform
{
private:
	const float bevel;

public:
	EndcapTransform(float bevel) : bevel(bevel) {}

	void operator()(
		G3D::Vector3& vertex,
		G3D::Vector3& normal,
		G3D::Vector2& tex,
		const G3D::Vector3& radius,
		const G3D::Vector2int16& ivertex
	);
};

class HeadBuilder : public LevelBuilder
{
public:
	const float bevel;
	const unsigned int elements;

	HeadBuilder(
		G3D::ReferenceCountedPointer<RBX::RenderNew::Mesh::Level> level,
		G3D::Vector3 size,
		RenderSurfaceTypes surfaceTypes,
		unsigned int elements,
		float bevel
	)
		: LevelBuilder(level, G3D::Vector3(std::min(size.x, size.z), size.y, std::min(size.x, size.z)), surfaceTypes),
		  bevel(bevel), elements(elements)
	{
	}

protected:
	void buildTop(Purpose purpose) override;
	void buildBottom(Purpose purpose) override;
	void buildLeft(Purpose purpose) override;
	void buildRight(Purpose purpose) override;
	void buildFront(Purpose purpose) override;
	void buildBack(Purpose purpose) override;
};

inline void CylinderTransform::operator()(
	G3D::Vector3& vertex,
	G3D::Vector3& normal,
	G3D::Vector2& tex,
	const G3D::Vector3& radius,
	const G3D::Vector2int16& ivertex
)
{
	const float yaw = vertex.x * 0.785398185f / radius.x;
	// Pitch must follow the continuous v coordinate: ivertex.y is per-strip
	// (QuadVolume restarts it for every texture strip), which made the
	// pitch jump backwards at strip boundaries and dropped rows.
	const float pitch = radius.y > 1e-6f ? vertex.y * 1.57079637f / radius.y : 0.0f;

	vertex.x = (radius.x - bevel * (1.0 - cos(pitch))) * sin(yaw);
	const bool upperHemisphere = vertex.y >= 0.0f;
	if (upperHemisphere) {
		vertex.y = radius.y - (1.0 - sin(pitch)) * bevel;
	}
	else {
		vertex.y = (sin(pitch) + 1.0) * bevel - radius.y;
	}
	vertex.z = (radius.z - bevel * (1.0 - cos(pitch))) * cos(yaw);

	normal.x = cos(pitch) * sin(yaw);
	normal.y = sin(pitch);
	normal.z = cos(pitch) * cos(yaw);

	const float bevelLength = bevel * 1.57079637f;
	const float squish = bevelLength / (radius.y + bevelLength - bevel);

	tex.y = upperHemisphere
				? tex.y * squish
				: 2 * radius.y - (1.0 - (float) ((tex.y - radius.y) / radius.y)) * squish * radius.y;
}

inline void EndcapTransform::operator()(
	G3D::Vector3& vertex,
	G3D::Vector3& normal,
	G3D::Vector2& tex,
	const G3D::Vector3& radius,
	const G3D::Vector2int16& ivertex
)
{
	float ratio;
	if (fabs(vertex.y) >= fabs(vertex.x)) {
		if (vertex.y == 0) {
			ratio = 0;
		}
		else {
			ratio = fabs(vertex.y) / vertex.xy().length();
			ratio *= 1.0 - bevel / radius.y;
		}
	}
	else {
		if (vertex.x == 0) {
			ratio = 0;
		}
		else {
			ratio = fabs(vertex.x) / vertex.xy().length();
			ratio *= 1.0 - bevel / radius.x;
		}
	}
	vertex.x *= ratio;
	vertex.y *= ratio;
}

inline void HeadBuilder::buildTop(Purpose purpose)
{
	buildFace<RBX::NORM_Y>(EndcapTransform(bevel), elements, elements, purpose);
}

inline void HeadBuilder::buildBottom(Purpose purpose)
{
	buildFace<RBX::NORM_Y_NEG>(EndcapTransform(bevel), elements, elements, purpose);
}

inline void HeadBuilder::buildLeft(Purpose purpose)
{
	buildFace<RBX::NORM_X_NEG>(CylinderTransform(bevel, elements), elements, elements, purpose);
}

inline void HeadBuilder::buildRight(Purpose purpose)
{
	buildFace<RBX::NORM_X>(CylinderTransform(bevel, elements), elements, elements, purpose);
}

inline void HeadBuilder::buildFront(Purpose purpose)
{
	buildFace<RBX::NORM_Z_NEG>(CylinderTransform(bevel, elements), elements, elements, purpose);
}

inline void HeadBuilder::buildBack(Purpose purpose)
{
	buildFace<RBX::NORM_Z>(CylinderTransform(bevel, elements), elements, elements, purpose);
}

HeadMesh::HeadMesh(const G3D::Vector3& partSize, RenderSurfaceTypes surfaceTypes)
{
	const float bevel = std::min(std::min(partSize.x, partSize.z) * 0.25f, partSize.y * 0.5f);

	levels.append(new RenderNew::Mesh::Level(G3D::RenderDevice::QUADS));
	{
		RenderNew::Mesh::LevelRef level = levels.last();
		HeadBuilder builder(level, partSize, surfaceTypes, 9, bevel);
		builder.build(LevelBuilder::Surface);
	}
}

HeadMesh::HeadMesh(const G3D::Vector3& size, NormalId decalFace)
{
	const float bevel = std::min(std::min(size.x, size.z) * 0.25f, size.y * 0.5f);

	RenderNew::Mesh::Level* level = new RenderNew::Mesh::Level(G3D::RenderDevice::QUADS);

	levels.append(level);

	HeadBuilder builder(level, size, RenderSurfaceTypes(), 9, bevel);

	builder.buildFace(decalFace, LevelBuilder::Decal);
}

HeadMesh::HeadMesh(const G3D::Vector3& size, NormalId textureFace, const G3D::Vector2& studsPerTile)
{
	const float bevel = std::min(std::min(size.x, size.z) * 0.25f, size.y * 0.5f);

	RenderNew::Mesh::Level* level = new RenderNew::Mesh::Level(G3D::RenderDevice::QUADS);

	levels.append(level);

	HeadBuilder builder(level, size, RenderSurfaceTypes(), 9, bevel);

	const G3D::Vector3 builderSize(std::min(size.x, size.z), size.y, std::min(size.x, size.z));
	builder.textureScale = mapToUvw_Legacy(builderSize, textureFace).xy() * 2.0 / studsPerTile;

	builder.buildFace(textureFace, LevelBuilder::Decal);
}

template HeadMesh* MeshFactory<HeadMesh, 1>::create(const G3D::Vector3&, RenderSurfaceTypes);

template HeadMesh* MeshFactory<HeadMesh, 1>::createDecal(const G3D::Vector3&, NormalId);

template HeadMesh* MeshFactory<HeadMesh, 1>::createTexture(const G3D::Vector3&, NormalId, const G3D::Vector2&);

} // namespace RBX::ViewNew
