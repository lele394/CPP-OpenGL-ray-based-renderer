#!/usr/bin/env bash
# Previous build cleanup
rm -rf build
rm -rf shaders

# reqs directories
mkdir build
mkdir build/shaders

# Copy shaders
cp ./shader.glsl ./build/shaders/shader.glsl
cp ./vertex.glsl ./build/shaders/vertex.glsl
cp ./voxel.glsl ./build/shaders/voxel.glsl
cp ./build_octree.glsl ./build/shaders/build_octree.glsl

# Copy settings
cp ./settings.yaml ./build/settings.yaml

# copy test voxel data
# python test_data.py
# cp ./data.bin ./build/data.bin

cd build
cmake ..
make
./ShaderDemo