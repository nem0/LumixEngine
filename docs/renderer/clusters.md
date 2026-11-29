# Cluster rendering

Meshes can be rendered as a DAG of small triangle clusters (similar to Nanite). The GPU picks the clusters to draw every frame, so the level of detail is continuous, there is no popping between discrete LODs, and the cost depends on the screen resolution rather than on the scene complexity.

Data layouts are in [mesh_clusters.h](../../src/renderer/mesh_clusters.h), they are shared with the shaders.

## Overview

```
import:   mesh -> clusters -> DAG -> groups -> pages           (cluster_builder.cpp, cluster_pages.cpp)
load:     tables in GPU cluster data buffer, pages streamed     (cluster_streaming.cpp)
per view: instance cull -> tree traversal -> cluster cull -> sort into draws -> indirect draw
```

## Import

The model importer builds the clusters ([cluster_builder.h](../../src/renderer/editor/cluster_builder.h)):

1. Triangles are split into clusters of up to 124 triangles.
2. Neighbouring clusters are grouped, each group is simplified to half the triangles and split into new, coarser clusters. This repeats until one cluster is left (or simplification stalls). 
3. Every cluster stores a geometric `error` (object space) and the `error` and bounds of its parent. All clusters with the same parent share the parent's values, so they always agree on whether the parent is accurate enough. The selected cut through the DAG therefore has no holes and no overlaps.
4. Optional: groups that can't be simplified further (foliage, thin geometry) switch to voxel clusters (`index_count == 0`, 4x4x4 bricks), see `MeshVoxelClusterHeaderGPU`.
5. Each cluster gets its own vertices (max 256), positions are quantized to a lattice of the whole mesh and bit-packed relative to the cluster, attributes (tangent frame, UV, AO, color) follow in the same bit stream. Indices are local to the cluster.

Simplification doesn't create new vertices, only the borders of clusters in a level may be dilated (`dilate_borders`).

Sibling clusters (the ones with the same parent) form a **group**, and groups are packed into **pages** (~128 KB, the unit of streaming). Pages are written to the compiled model. Changing the constants requires reimporting models.

## Selecting clusters

A cluster is drawn if its error projected on the screen is small enough and the error of its parent is not (`error * scale <= lod_k * distance`).

Evaluating that for every cluster would be too slow, so there are trees of nodes (`MeshNodeGPU`) over runs of consecutive clusters of each DAG level. A node stores the smallest error of its clusters and the largest error of their parents, so a whole subtree can be skipped if no cluster in it can be selected, or if the parents are already good enough.

Passes ([scene_cull.hlsl](../../data/shaders/gpu_scene/scene_cull.hlsl), [cluster_cull.hlsl](../../data/shaders/gpu_scene/cluster_cull.hlsl), [cluster_tree.hlsli](../../data/shaders/gpu_scene/cluster_tree.hlsli)):

1. **Instance cull** - frustum test of each model instance (and chunk instance of instanced models). Visible instances test the roots of their tree (the last nodes of the model). The needed roots go to a ring of (item, node) entries in the scratch buffer.
2. **Tree traversal** - persistent threads consume the ring, test the children of each node (frustum + error bounds) and push the needed ones, so the ring only holds needed nodes. Needed leaf nodes are appended to a list instead.
3. **Cluster cull** (`LEAF_CULL`) - one thread per cluster: error test, frustum test and occlusion test. Selected clusters are appended to `selected` (voxel clusters to a separate list).
4. **Variants** ([scene_variants.hlsl](../../data/shaders/gpu_scene/scene_variants.hlsl)) - selected clusters are counted and sorted into variants (clusters with the same material program), and one indirect draw command per variant is written. Draw instance entries point to the cluster and the instance, vertex shaders pull transforms and vertices directly ([vertex_pulling.hlsli](../../data/shaders/gpu_scene/vertex_pulling.hlsli)).

Models without clusters are in the same scene but use discrete LODs ([gpu_lod_models.h](../../src/renderer/gpu_lod_models.h)); they skip steps 2 and 3.

### Occlusion culling

Two passes, for the main camera, see `cullOcclusion` and `buildHZB` in [render.evox](../../data/scripts/core/render.evox):

1. Clusters hidden in the HZB (depth pyramid) of the previous frame are not drawn but appended to an `occluded` list. Everything else is drawn.
2. A new HZB is built from the result, the `occluded` clusters are tested against it (`POST_OCCLUDED`) and the visible ones are drawn (`renderPostCull`).
3. The final HZB, built after all the opaque geometry, is used by the next frame.

## Streaming

([cluster_streaming.h](../../src/renderer/cluster_streaming.h), `ClusterStreamer` and `ClusterStream`)

- Tables of a mesh (clusters, nodes, vertex headers, group table) are always resident in one big GPU buffer of cluster data (256 MB pool). Only the payload of groups (vertex stream and indices) is paged in and out.
- Pages with no parent group (the coarsest clusters) and small coarse pages (16 KB) are **permanent**, so every mesh can always be drawn, however coarse.
- The culling shader writes a **feedback** bit for each page that was used or that is needed because a cluster is not accurate enough and its children aren't loaded. The renderer reads it back, reads the pages from the model file asynchronously, and uploads up to 16 pages per frame.
- A cluster whose children are not loaded is drawn as if it was accurate enough (unless its parent is drawn instead). Because of that, the invariant is that **a group is loaded only if the groups it is refined from are loaded**. Parents are loaded first and evicted last, `MeshNodeGPU::unrefined` tells the traversal not to skip such nodes.
- When the pool is full, least recently used pages are evicted (with a minimum residency of 30 frames, priority is the error the page removes).

## Debugging

`DebugShow::MESH_CLUSTERS`, `MESH_TRIANGLES` and `VOXEL_BRICKS` visualize the selected cut (see [debug_view.evox](../../data/scripts/core/render/debug_view.evox)). The culling camera can be frozen to inspect the selection from outside.
