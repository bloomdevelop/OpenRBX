#ifndef RENDERLIBNEW_AGGREGATINGSCENEMANAGER_H
#define RENDERLIBNEW_AGGREGATINGSCENEMANAGER_H

#include "renderlibnew/Chunk.h"
#include "renderlibnew/Material.h"
#include "renderlibnew/RenderScene.h"

#include <G3D/Color3uint8.h>
#include <G3D/ReferenceCount.h>
#include <map>
#include <set>
#include <vector>

namespace RBX::RenderNew {

class AggregatingSceneManager : public SceneManager
{
public:
	struct BucketKey
	{
		bool castsShadows;
		bool cullable;
		float polygonOffset;
		G3D::ReferenceCountedPointer<Material> material;
		// Mega-texture materials are shared across colours; without the tint
		// in the key, differently coloured translucent parts would aggregate
		// into one mesh and lose their individual shadow colours.
		G3D::Color3uint8 shadowTint;

		BucketKey(const G3D::ReferenceCountedPointer<Chunk>& chunk)
			: castsShadows(chunk->castsShadows()), cullable(chunk->cullable()), polygonOffset(chunk->polygonOffset),
			  material(chunk->getMaterial()), shadowTint(chunk->shadowTint())
		{
		}

		bool operator<(const BucketKey& that) const;
	};

	class Bucket : public G3D::ReferenceCountedObject
	{
	public:
		Bucket() = default;
		Bucket(const Bucket&) = delete;
		Bucket& operator=(const Bucket&) = delete;

		bool dequeueSleepingChunk(const G3D::ReferenceCountedPointer<Chunk>& chunk);
		void addToQueue(const G3D::ReferenceCountedPointer<Chunk>& chunk);
		void optimize(AggregatingSceneManager& sceneManager, double maxTime);
		void clear() { queue.clear(); }
		bool queueEmpty() const { return queue.empty(); }

		using Queue = std::vector<G3D::ReferenceCountedPointer<Chunk>>;

	private:
		Queue queue;

	public:
	};

	using BucketRef = G3D::ReferenceCountedPointer<Bucket>;

private:
	std::map<BucketKey, BucketRef> buckets;
	std::set<G3D::WeakReferenceCountedPointer<Chunk>> invalidSleepingModels;
	std::set<G3D::WeakReferenceCountedPointer<Chunk>> invalidMovingModels;

public:
	static unsigned int aggregationSize;

	AggregatingSceneManager(RenderScene* renderScene);
	~AggregatingSceneManager() override;

	void invalidateModel(const G3D::ReferenceCountedPointer<Chunk>& chunk, bool isSleeping) override;
	void addModel(const G3D::ReferenceCountedPointer<Chunk>& chunk) override;
	void removeModel(const G3D::ReferenceCountedPointer<Chunk>& chunk) override;
	void clear() override;
	void setSleeping(const G3D::ReferenceCountedPointer<Chunk>& chunk, bool sleeping) override;
	void prerender(double optimizationTime) override;

private:
	void dequeueSleepingChunk(const G3D::ReferenceCountedPointer<Chunk>& chunk);
	void queueSleepingChunk(const G3D::ReferenceCountedPointer<Chunk>& chunk);
	void deconstructAggregate(G3D::ReferenceCountedPointer<AggregateChunk> aggregate);
};

} // namespace RBX::RenderNew

#endif // RENDERLIBNEW_AGGREGATINGSCENEMANAGER_H
