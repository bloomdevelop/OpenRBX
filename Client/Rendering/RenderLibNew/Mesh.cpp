#include "renderlibnew/Mesh.h"

#include "renderlibnew/Chunk.h"

#include <G3D/Log.h>
#include <rbxgraphics/Renderer.h>
#include <unordered_map>

namespace RBX::RenderNew {

G3D::MeshAlg::Geometry Mesh::visibleGeometry;
G3D::Array<G3D::Vector2> Mesh::texCoordArray;
G3D::Array<G3D::Vector3> Mesh::tangentArray;
G3D::VAR Mesh::vertexVAR;
G3D::VAR Mesh::normalVAR;
G3D::VAR Mesh::texCoordVAR;
G3D::VAR Mesh::tangentVAR;
Mesh::VertexList Mesh::vertexRefCounts;
Mesh::VertexList Mesh::freeList;
bool Mesh::varDirty = true;

static int vertexRefCount;
static bool anyVertexAllocated;
static bool staticsInitialized;

void Mesh::endRender(G3D::RenderDevice* rd)
{
	rd->endIndexedPrimitives();
}

unsigned int Mesh::allocVertex(unsigned int i, unsigned int count)
{
	vertexRefCounts[i] += count;
	vertexRefCount += count;

	return i;
}

const Mesh::LevelRef Mesh::detailLevel(float meshLOD) const
{
	return levels[detailIndex(levels.size() * meshLOD)].getPointer();
}

void Mesh::sendGeometry(const Level* lvl, G3D::RenderDevice* rd)
{
	if (lvl != nullptr && lvl->indexArray.size() > 0) {
		rd->sendIndices(lvl->primitive, lvl->indexArray);
	}
}

Mesh::Level::Level() : primitive(G3D::RenderDevice::TRIANGLES), m_glMeshDirty(true)
{
}

std::shared_ptr<RBX::Graphics::Mesh> Mesh::Level::getGLMesh(RBX::Graphics::Renderer* renderer)
{
	if (!renderer) {
		return nullptr;
	}

	if (m_glMesh && !m_glMeshDirty) {
		return m_glMesh;
	}

	if (primitive != G3D::RenderDevice::TRIANGLES && primitive != G3D::RenderDevice::QUADS) {
		return nullptr;
	}

	RBX::Graphics::MeshData data;
	std::unordered_map<unsigned int, unsigned int> remap;
	remap.reserve(indexArray.size());

	auto appendVertex = [&](unsigned int index) -> unsigned int {
		auto existing = remap.find(index);
		if (existing != remap.end()) {
			return existing->second;
		}

		const G3D::Vector3& position = visibleGeometry.vertexArray[index];
		const G3D::Vector3& normal = visibleGeometry.normalArray[index];
		const G3D::Vector2& texCoord = texCoordArray[index];

		RBX::Graphics::Vertex vertex;
		vertex.x = position.x;
		vertex.y = position.y;
		vertex.z = position.z;
		vertex.nx = normal.x;
		vertex.ny = normal.y;
		vertex.nz = normal.z;
		vertex.u = texCoord.x;
		vertex.v = texCoord.y;
		vertex.color = 0xffffffffu;

		unsigned int newIndex = static_cast<unsigned int>(data.vertices.size());
		data.vertices.push_back(vertex);
		remap[index] = newIndex;
		return newIndex;
	};

	if (primitive == G3D::RenderDevice::TRIANGLES) {
		data.indices.reserve(indexArray.size());
		for (int i = 0; i < indexArray.size(); ++i) {
			data.indices.push_back(appendVertex(indexArray[i]));
		}
	}
	else {
		data.indices.reserve(indexArray.size() / 4 * 6);
		for (int i = 0; i + 3 < indexArray.size(); i += 4) {
			unsigned int i0 = appendVertex(indexArray[i + 0]);
			unsigned int i1 = appendVertex(indexArray[i + 1]);
			unsigned int i2 = appendVertex(indexArray[i + 2]);
			unsigned int i3 = appendVertex(indexArray[i + 3]);
			data.indices.push_back(i0);
			data.indices.push_back(i1);
			data.indices.push_back(i3);
			data.indices.push_back(i3);
			data.indices.push_back(i1);
			data.indices.push_back(i2);
		}
	}

	m_glMesh = renderer->createMesh(data);
	m_glMeshDirty = false;
	return m_glMesh;
}

void Mesh::invalidateGLMeshes()
{
	for (int i = 0; i < levels.size(); ++i) {
		levels[i]->m_glMesh.reset();
		levels[i]->m_glMeshDirty = true;
	}
}

G3D::ReferenceCountedPointer<Mesh> Mesh::aggregate(
	const std::vector<G3D::ReferenceCountedPointer<Chunk>>& chunkArray,
	G3D::CoordinateFrame& outCFrame,
	float& outBoundingRadius
)
{
	return nullptr;
}

unsigned int Mesh::allocVertex(
	const G3D::Vector3& vertex, const G3D::Vector3& normal, const G3D::Vector2& tex, bool share
)
{
	if (!anyVertexAllocated) {
		anyVertexAllocated = true;
	}
	varDirty = true;

	if (freeList.size() == 0) {
		int index = visibleGeometry.vertexArray.size();

		visibleGeometry.vertexArray.append(vertex);
		visibleGeometry.normalArray.append(normal);
		texCoordArray.append(tex);
		vertexRefCounts.append(1);
		vertexRefCount++;

		return index;
	}

	unsigned int index = freeList.last();
	freeList.resize(freeList.size() - 1, false);

	visibleGeometry.vertexArray[index] = vertex;
	visibleGeometry.normalArray[index] = normal;
	texCoordArray[index] = tex;
	vertexRefCounts[index] = 1;
	vertexRefCount++;

	return index;
}

void Mesh::freeVertex(unsigned int index)
{
	if (vertexRefCounts.getCArray() != nullptr && vertexRefCounts.size() != 0) {
		vertexRefCount--;
		if (vertexRefCount < 20) {
			G3D::Log::common()->printf("vertexRefCount = %d\n", vertexRefCount);
		}

		int refCount = vertexRefCounts[index];
		if (refCount == 1) {
			vertexRefCounts[index] = 0;
			freeList.append(index);
		}
		else {
			vertexRefCounts[index] = refCount - 1;
		}
	}
}

Mesh::Level::~Level()
{
	for (int i = 0; i < indexArray.size(); i++) {
		freeVertex(indexArray[i]);
	}
}

void Mesh::makeVAR()
{
	if (varDirty) {
		G3D::VARAreaRef area =
			G3D::VARArea::create(visibleGeometry.vertexArray.size() * 44 + 1024, G3D::VARArea::WRITE_ONCE);

		vertexVAR = G3D::VAR(visibleGeometry.vertexArray, area);
		normalVAR = G3D::VAR(visibleGeometry.normalArray, area);
		texCoordVAR = G3D::VAR(texCoordArray, area);
		tangentVAR = G3D::VAR(tangentArray, area);

		varDirty = false;
	}
}

void Mesh::beginRender(G3D::RenderDevice* rd, bool usetexCoords, bool useTangent)
{
	makeVAR();
	rd->beginIndexedPrimitives();

	if (vertexVAR.valid()) {
		rd->setVertexArray(vertexVAR);
	}

	if (normalVAR.valid()) {
		rd->setNormalArray(normalVAR);
	}

	if (usetexCoords) {
		if (texCoordVAR.valid()) {
			rd->setTexCoordArray(0, texCoordVAR);
		}
	}

	if (useTangent) {
		if (tangentVAR.valid()) {
			rd->setTexCoordArray(2, tangentVAR);
		}
	}
}

void Mesh::initStatics()
{
	visibleGeometry.vertexArray.resize(1);
	visibleGeometry.normalArray.resize(1);
	texCoordArray.resize(1);
	tangentArray.resize(1);
	vertexRefCounts.resize(1);
	vertexRefCounts[0] = 1;
	freeList.resize(0);
}

Mesh::Mesh()
{
	if (!staticsInitialized) {
		initStatics();
		staticsInitialized = true;
	}

	m_meshType = 0;
}

Mesh::~Mesh() = default;

} // namespace RBX::RenderNew
