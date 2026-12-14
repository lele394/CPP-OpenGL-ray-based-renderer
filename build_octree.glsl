#version 430 core

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

uniform ivec3 worldDim;
uniform int chunkSize;

struct Voxel {
    uint material;
};

layout(std430, binding = 0) buffer RawVoxelData {
    Voxel voxels[];
};

layout(std430, binding = 1) buffer OctreeData {
    uint octreeNodes[];
};

// Chunk dirty flags (one uint per chunk): bit 1 = octree dirty.
// Consumed + cleared here; the CPU copy in main.cpp stays in sync.
layout(std430, binding = 2) buffer ChunkFlags {
    uint chunkFlags[];
};

// Derived constants
const int MAX_MATERIAL = 4;

int floor_div(int a, int b) {
    return (a >= 0 ? a / b : ((a - b + 1) / b));
}

int worldToChunkIndex(ivec3 chunkCoord) {
    return chunkCoord.z * worldDim.y * worldDim.x + chunkCoord.y * worldDim.x + chunkCoord.x;
}

// Compute local voxel index inside chunk
int localVoxelIndex(ivec3 localPos) {
    return localPos.z * chunkSize * chunkSize + localPos.y * chunkSize + localPos.x;
}

// Compute per-chunk offset
int voxelChunkOffset(int chunkIndex) {
    return chunkIndex * (chunkSize * chunkSize * chunkSize);
}

int octreeChunkOffset(int chunkIndex, int octreeNodesPerChunk) {
    return chunkIndex * octreeNodesPerChunk;
}

// Build one octree node for a region of the voxel buffer.
// Node encoding (consumed by shader.glsl raymarchOctree):
//   bits 0-3 : most-frequent material (0 = air, 1..MAX_MATERIAL)
//   bit  16  : region contains at least one non-air cell
//   bit  17  : region is fully air (no non-air cells)
//   bit  18  : region is uniform (all cells share one material)
// Bits 16-18 are required for correct traversal: "most frequent material"
// alone is lossy (e.g. a 60%-air chunk would root at material 0 and the
// raymarcher would skip real geometry inside it).
uint buildNodeValue(int chunkIndex, ivec3 regionMin, int regionSize) {
    int counts[5] = int[5](0,0,0,0,0);
    int chunkOffset = voxelChunkOffset(chunkIndex);

    for (int z = 0; z < regionSize; ++z)
    for (int y = 0; y < regionSize; ++y)
    for (int x = 0; x < regionSize; ++x) {
        ivec3 localPos = regionMin + ivec3(x,y,z);
        if (any(greaterThanEqual(localPos, ivec3(chunkSize))))
            continue;

        int localIdx = localVoxelIndex(localPos);
        uint mat = voxels[chunkOffset + localIdx].material;
        if (mat <= MAX_MATERIAL)
            counts[mat]++;
    }

    int maxMat = 0;
    for (int i = 1; i <= MAX_MATERIAL; ++i)
        if (counts[i] > counts[maxMat])
            maxMat = i;

    int nonAir = 0;
    for (int i = 1; i <= MAX_MATERIAL; ++i)
        nonAir += counts[i];
    int distinct = 0;
    for (int i = 0; i <= MAX_MATERIAL; ++i)
        if (counts[i] > 0)
            distinct++;

    uint node = uint(maxMat);
    if (nonAir > 0)    node |= uint(1) << 16; // contains non-air
    if (nonAir == 0)   node |= uint(1) << 17; // fully air
    if (distinct == 1) node |= uint(1) << 18; // uniform
    return node;
}

// Octree shape parameters, computed in main() (integer-safe log2 of chunkSize)
int levels;
int octreeNodesPerChunk;

void buildOctreeForChunk(ivec3 chunkCoord) {
    int chunkIndex = worldToChunkIndex(chunkCoord);
    int writeBase = octreeChunkOffset(chunkIndex, octreeNodesPerChunk);

    int writeIndex = writeBase;

    // Build pyramid from coarse to fine
    for (int level = 0; level <= levels; ++level) {
        int size = chunkSize >> level;
        int step = size;

        for (int z = 0; z < chunkSize; z += step)
        for (int y = 0; y < chunkSize; y += step)
        for (int x = 0; x < chunkSize; x += step) {
            octreeNodes[writeIndex++] = buildNodeValue(chunkIndex, ivec3(x,y,z), step);
        }
    }
}

void main() {
    ivec3 chunkCoord = ivec3(gl_GlobalInvocationID);

    if (any(greaterThanEqual(chunkCoord, worldDim)))
        return;

    // levels = log2(chunkSize), integer-safe; nodes = full octree size for one chunk
    levels = 0;
    for (int s = chunkSize; s > 1; s >>= 1) levels++;
    int totalNodes = 0, nodesAtLevel = 1;
    for (int l = 0; l <= levels; ++l) { totalNodes += nodesAtLevel; nodesAtLevel *= 8; }
    octreeNodesPerChunk = totalNodes;

    int chunkIndex = worldToChunkIndex(chunkCoord);

    // Skip chunks whose octree is already clean
    if ((chunkFlags[chunkIndex] & uint(2)) == 0u)
        return;

    buildOctreeForChunk(chunkCoord);

    chunkFlags[chunkIndex] &= ~uint(2); // octree for this chunk is now clean
}
