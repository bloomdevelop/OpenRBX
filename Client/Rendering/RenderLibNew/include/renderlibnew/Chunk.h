#ifndef RENDERLIBNEW_CHUNK_H
#define RENDERLIBNEW_CHUNK_H

#include "renderlib/RenderStats.h"
#include "renderlibnew/Material.h"
#include "renderlibnew/Mesh.h"

#include <G3D/Array.h>
#include <G3D/CoordinateFrame.h>
#include <G3D/GLight.h>
#include <G3D/ReferenceCount.h>
#include <GLG3D/RenderDevice.h>
#include <vector>

namespace RBX::RenderNew {

class AggregateChunk;

class Chunk : public G3D::ReferenceCountedObject
{
public:
	static const float DECAL_OFFSET;
	static const float TEXTURE_OFFSET;

	float m_renderImportance;
	float polygonOffset;
	float radius;

	Chunk(float polygonOffset);

	~Chunk() override;

	virtual bool cachesShadows() const { return false; }

	virtual void renderShadows(G3D::RenderDevice* rd, const G3D::GLight& source, bool caps, float shadowVertexDistance)
	{
	}
	virtual bool castsShadows() const = 0;
	virtual bool cullable() const = 0;
	// Colour this chunk transmits into its shadow. This is per-chunk state,
	// not material state: mega-texture materials are shared between parts of
	// different colours, so the tint cannot live on the material alone.
	virtual G3D::Color3 shadowTint();
	virtual G3D::ReferenceCountedPointer<Material> getMaterial() = 0;
	virtual G3D::ReferenceCountedPointer<Mesh> getMesh() = 0;
	// Already-built mesh, or null if none: never builds. Safe to call on a
	// partially constructed chunk, unlike getMesh() (which may dispatch to a
	// derived-class builder that is pure virtual in the chunk being built).
	virtual G3D::ReferenceCountedPointer<Mesh> peekMesh() { return nullptr; }
	virtual const G3D::CoordinateFrame& cframe() = 0;

	virtual void setRenderImportance(float renderImportance) { m_renderImportance = renderImportance; }

	virtual float getRenderImportance() { return m_renderImportance; }

	G3D::WeakReferenceCountedPointer<AggregateChunk> aggregate;
};

class AggregateChunk : public Chunk
{
private:
	G3D::ReferenceCountedPointer<Material> material;
	G3D::ReferenceCountedPointer<Mesh> mesh;
	G3D::CoordinateFrame _cframe;
	G3D::Color3 _shadowTint = G3D::Color3::white();
	bool _castsShadows;
	bool _cullable;

public:
	static bool randomColors;
	static const G3D::CoordinateFrame identity;

	bool cachesShadows() const override { return true; }

	bool castsShadows() const override { return _castsShadows; }

	bool cullable() const override { return _cullable; }

	G3D::Color3 shadowTint() override { return _shadowTint; }

	const G3D::CoordinateFrame& cframe() override { return _cframe; }

	G3D::ReferenceCountedPointer<Material> getMaterial() override { return material; }

	G3D::ReferenceCountedPointer<Mesh> getMesh() override { return mesh; }
	G3D::ReferenceCountedPointer<Mesh> peekMesh() override { return mesh; }

	using Components = std::vector<G3D::ReferenceCountedPointer<Chunk>>;

	Components components;

	AggregateChunk(const G3D::ReferenceCountedPointer<Chunk>& firstChunk);
	~AggregateChunk() override;

	void makeMesh();
};

} // namespace RBX::RenderNew

#endif // RENDERLIBNEW_CHUNK_H
