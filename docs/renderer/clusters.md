# Cluster rendering

Meshes can be rendered as a DAG of small triangle clusters (similar to Nanite). The GPU picks the clusters to draw every frame, so the level of detail is continuous, there is no popping between discrete LODs, and the cost depends on the screen resolution rather than on the scene complexity.

Data layouts are in [mesh_clusters.h](../../src/renderer/mesh_clusters.h), they are shared with the shaders.

## Overview

```
import:   mesh -> clusters -> DAG -> groups -> pages           (cluster_builder.cpp, cluster_pages.cpp)
load:     tables in GPU cluster data buffer, pages streamed     (cluster_streaming.cpp)
per view: instance cull -> group cull -> cluster cull -> sort into draws -> indirect draw
```

## Import

The model importer builds the clusters ([cluster_builder.h](../../src/renderer/editor/cluster_builder.h)):

1. Triangles are split into clusters of up to 124 triangles.
2. Neighbouring clusters are grouped, each group is simplified to half the triangles and split into new, coarser clusters. This repeats until one cluster is left (or simplification stalls). 
3. The errors (object space) are stored per group, not per cluster: a row of the table of groups has the `parent_error` and parent sphere shared by its clusters, and the error of a cluster is the `parent_error` of the group of its children (`refined_group`). All clusters with the same parent share the parent's values, so they always agree on whether the parent is accurate enough. The selected cut through the DAG therefore has no holes and no overlaps.
4. Optional: groups switch to voxel clusters (`index_count == 0`, 4x4x4 bricks, see `MeshVoxelClusterHeaderGPU`) when simplification stalls (foliage, thin geometry) or their error reaches the voxel error threshold (`ClusterVoxelSource`).
5. Each cluster gets its own vertices (max 256), positions are quantized to a lattice of the whole mesh and bit-packed relative to the cluster, attributes (tangent frame, UV, AO, color) follow in the same bit stream. Indices are local to the cluster.

Simplification doesn't create new vertices, only the borders of clusters in a level may be dilated (`dilate_borders`).

Sibling clusters (the ones with the same parent) form a **group**, and groups are packed into **pages** (~128 KB, the unit of streaming). Pages are written to the compiled model. Changing the constants requires reimporting models, and so does changing the layout of the groups and levels: the compiled model has `MeshClusters::LAYOUT_MARKER`, a model without it is rejected with a message to compile it again.

## Selecting clusters

A cluster is drawn if its error projected on the screen is small enough and the error of its parent is not (`error * scale <= lod_k * distance`).

Evaluating that for every cluster would be too slow, so the culling tests groups and levels first. All the clusters of a group share the parent error. A row of the table of groups (`MeshGroupGPU`) has, besides the addresses of the group, a bounding sphere, a sphere to measure the distance from, and the smallest error of its clusters. Each level of the DAG has a record (`MeshLodGPU`) with the same data for the whole level, the groups of a level are consecutive. A group or a level is skipped, with all its clusters, if no cluster in it can be selected: the smallest error is too large for the distance, or the largest error of the parents (the error of the parent of the group) is small enough to be drawn instead. There is nothing between a level and its groups, the groups of a needed level are tested one by one.

Passes ([scene_cull.hlsl](../../data/shaders/gpu_scene/scene_cull.hlsl), [cluster_cull.hlsl](../../data/shaders/gpu_scene/cluster_cull.hlsl), [cluster_tree.hlsli](../../data/shaders/gpu_scene/cluster_tree.hlsli)):

1. **Instance cull** - frustum test of each model instance (and chunk instance of instanced models). Visible instances test the records of their levels (`MeshLodGPU`, after the clusters of the model). The groups of a needed level go to a list of entries (item, a range of up to 64 groups) in the scratch buffer. A level that has one group (the coarsest levels, the ones that instances far away need) skips the next step: its clusters go to the list of candidates directly, the test of the level is the test of its group.
2. **Group cull** (`GROUP_CULL`, its indirect arguments are written by `GROUP_ARGS`) - a thread group for each entry of the list, a thread for each group of the range (frustum + error bounds). The clusters of the needed groups are appended to a list of candidates, one entry (instance, cluster) each.
3. **Cluster cull** (`LEAF_CULL`) - one thread per candidate cluster: error test, frustum test and occlusion test. Selected clusters are appended to `selected`, voxel clusters to a separate list that [voxel_bricks.hlsl](../../data/shaders/voxels/voxel_bricks.hlsl) expands into bricks, drawn as screen-space quads.
4. **Variants** ([scene_variants.hlsl](../../data/shaders/gpu_scene/scene_variants.hlsl)) - the selected entries are counted per variant (`COUNT`), each variant gets a range of the draw instance buffer and its command (`SCAN`), and the entries are written into the ranges (`SCATTER`). Meshes with clusters share one variant per draw group (shader and render state); its command is the count of an ExecuteIndirect, and `EMIT_CLUSTER_COMMANDS` writes one `DrawIndexedIndirect` per cluster. Except in shadow views, the clusters of a draw group are sorted front to back into 32 depth bins. Draw instance entries point to the cluster and the instance, vertex shaders pull transforms and vertices directly ([vertex_pulling.hlsli](../../data/shaders/gpu_scene/vertex_pulling.hlsli)).

Models without clusters are in the same scene but use discrete LODs ([gpu_scene.h](../../src/renderer/gpu_scene.h)); they skip steps 2 and 3.

### Occlusion culling

Two passes, for the main camera, see `renderScene` (`.TWO_PASS`), `buildHZB`, and `renderPostCull` in [render.evox](../../data/scripts/core/render.evox):

1. Clusters hidden in the HZB (depth pyramid) of the previous frame are not drawn but appended to an `occluded` list. Everything else is drawn.
2. A new HZB is built from the result, the `occluded` clusters are tested against it (`POST_OCCLUDED`) and the visible ones are drawn (`renderPostCull`).
3. The final HZB, built after all the opaque geometry, is used by the next frame.

## Streaming

([cluster_streaming.h](../../src/renderer/cluster_streaming.h), `ClusterStreamer` and `ClusterStream`)

- Tables of a mesh (clusters, levels, vertex headers, group table) are always resident in one big GPU buffer of cluster data (256 MB pool). Only the payload of groups (vertex stream and indices) is paged in and out.
- Groups whose clusters have no parent (the coarsest level, or groups that could not be simplified) are **permanent**, and so are the coarsest of the other groups while the permanent groups of the mesh stay within 16 KB (`PERMANENT_BYTES`), so every mesh can always be drawn, however coarse. Permanent and streamed groups are in separate pages.
- The culling shader writes a **feedback** bit for each page that was used or that is needed because a cluster is not accurate enough and its children aren't loaded. The renderer reads it back, reads the pages from the model file asynchronously, and uploads up to 16 pages per frame.
- A cluster whose children are not loaded is drawn as if it was accurate enough (unless its parent is drawn instead). Because of that, the invariant is that **a group is loaded only if the groups it is refined from are loaded**. Parents are loaded first and evicted last, `MeshGroupGPU::UNREFINED` (and `MeshClusters::UNREFINED_FLAG` in `MeshLodGPU::count_and_flags` for a level) tells the culling not to skip such groups.
- When the pool is full, least recently used pages are evicted (with a minimum residency of 30 frames, priority is the error the page removes).

## Debugging

`DebugShow::MESH_CLUSTERS`, `MESH_TRIANGLES` and `VOXEL_BRICKS` visualize the selected cut (see [debug_view.evox](../../data/scripts/core/render/debug_view.evox)). The culling camera can be frozen to inspect the selection from outside.
