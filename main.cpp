#include "glad/gl.h"
#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>
#include <random>
#include <cstdlib>
#include <cstdio>

// Screen size
const int WIDTH_DEFAULT = 1280, HEIGHT_DEFAULT = 720;
int WIDTH = WIDTH_DEFAULT, HEIGHT = HEIGHT_DEFAULT; // overridden by settings.yaml start_resolution
// const int WIDTH = 1024, HEIGHT = 1080; // Cool dimension to use to display the world

int CHUNK_SIZE = 32; // settings.yaml: chunk_size (power of two); buffers sized from this at runtime
const glm::ivec3 WORLD_DIM = glm::ivec3(16, 2, 16);  // Wx, Wy, Wz

size_t CHUNK_VOXELS = (size_t)CHUNK_SIZE * CHUNK_SIZE * CHUNK_SIZE;
const size_t TOTAL_CHUNKS = WORLD_DIM.x * WORLD_DIM.y * WORLD_DIM.z;
const size_t TOTAL_VOXELS = TOTAL_CHUNKS * CHUNK_VOXELS;

// ===== Chunk dirty-flag system =====
// One uint per chunk, mirrored on the GPU in the ChunkFlags SSBO (binding = 2).
// Bits: 1 = voxel data dirty (regenerate chunk), 2 = octree dirty (rebuild nodes).
// The compute shaders consume + clear their own chunk's bits; the CPU copy stays
// authoritative and is the entry point for the future chunk-editing API.
const uint32_t CHUNK_FLAG_VOXELS_DIRTY = 1u << 0;
const uint32_t CHUNK_FLAG_OCTREE_DIRTY = 1u << 1;
const uint32_t CHUNK_FLAGS_ALL_DIRTY = CHUNK_FLAG_VOXELS_DIRTY | CHUNK_FLAG_OCTREE_DIRTY;

std::vector<uint32_t> chunkFlags; // CPU mirror of the GPU flags buffer
GLuint flagsSSBO = 0;             // GPU mirror (SSBO binding point 2)

// Mark a chunk's data dirty. Call this whenever voxel data changes (future
// chunk editing); re-dispatch the relevant compute shaders afterwards -- they
// skip clean chunks and clear their own bits on the GPU.
void markChunkDirty(int cx, int cy, int cz, uint32_t flags = CHUNK_FLAGS_ALL_DIRTY) {
    int idx = cz * WORLD_DIM.y * WORLD_DIM.x + cy * WORLD_DIM.x + cx;
    chunkFlags[idx] |= flags;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, flagsSSBO);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, idx * sizeof(uint32_t), sizeof(uint32_t), &chunkFlags[idx]);
}


// ===== settings.yaml =====
// Minimal "key: value" config (no external dep). Lines starting with '#' or
// blank lines are ignored; unknown keys are ignored.
struct Settings {
    bool octreeTraversal = false; // raymarch uses the octree instead of naive DDA
    bool debugCompare = false;    // RENDER_DEBUG 2: flag octree/naive mismatches
    int resX = 1280;             // start_resolution width
    int resY = 720;              // start_resolution height
    int chunkSize = 32;          // voxels per chunk edge (power of two)
    int maxSteps = 1024;         // ray-march step cap (lower = faster, changes grazing-ray colors)
    bool freezeCamera = false;   // ignore mouse/keyboard camera motion
    bool debugSteps = false;     // force the step-count view (Down arrow)
    bool headless = false;       // don't show the window (env SVO_HEADLESS=1 also works)
};

static std::string trimStr(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static bool parseBool(const std::string& v) {
    return v == "true" || v == "True" || v == "TRUE" || v == "1" || v == "yes" || v == "on";
}

// Accepts "1280x720", "1280X720", "1280,720" or "1280 720".
static bool parseRes(const std::string& v, int& w, int& h) {
    std::string s = v;
    for (char& c : s)
        if (c == 'x' || c == 'X' || c == ',' || c == '\t') c = ' ';
    int ww = 0, hh = 0;
    if (sscanf(s.c_str(), "%d %d", &ww, &hh) != 2) return false;
    if (ww <= 0 || hh <= 0) return false;
    w = ww; h = hh;
    return true;
}

static Settings loadSettings(const std::string& path) {
    Settings s;
    std::ifstream f(path);
    if (!f.is_open()) return s; // caller decides whether to warn
    std::string line;
    while (std::getline(f, line)) {
        size_t hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = trimStr(line.substr(0, colon));
        std::string val = trimStr(line.substr(colon + 1));
        if (key == "octree_traversal") s.octreeTraversal = parseBool(val);
        else if (key == "debug_compare") s.debugCompare = parseBool(val);
        else if (key == "start_resolution") { int w, h; if (parseRes(val, w, h)) { s.resX = w; s.resY = h; } }
        else if (key == "freeze_camera") s.freezeCamera = parseBool(val);
        else if (key == "debug_steps") s.debugSteps = parseBool(val);
        else if (key == "headless") s.headless = parseBool(val);
        else if (key == "max_steps") {
            int v = atoi(val.c_str());
            if (v >= 1 && v <= 1000000) s.maxSteps = v;
            else std::cerr << "[settings] max_steps must be 1..1000000, got '" << val
                          << "'; using " << s.maxSteps << std::endl;
        }
        else if (key == "chunk_size") {
            int cs = atoi(val.c_str());
            if (cs >= 2 && cs <= 256 && (cs & (cs - 1)) == 0) s.chunkSize = cs;
            else std::cerr << "[settings] chunk_size must be a power of two in 2..256, got '" << val
                          << "' -- keeping default\n";
        }
    }
    return s;
}
// ===== ! settings.yaml =====


// Dump the current framebuffer to a PPM (no image lib needed). Called after
// glDrawArrays, before the swap. Used to verify octree == naive DDA output.
static void saveScreenshotPPM(const char* path, int width, int height) {
    std::vector<unsigned char> pixels((size_t)width * height * 3);
    glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    std::ofstream out(path, std::ios::binary);
    out << "P6\n" << width << " " << height << "\n255\n";
    // glReadPixels is bottom-up, PPM is top-down -> flip rows
    for (int y = height - 1; y >= 0; --y)
        out.write(reinterpret_cast<const char*>(pixels.data() + (size_t)y * width * 3), (std::streamsize)width * 3);
    out.close();
    std::cout << "screenshot saved: " << path << "\r" << std::flush;
}



// Setup random number generator
// I just randomize the data I load lol <= I don't do that anymore
// std::random_device rd;
// std::mt19937 gen(rd());
// std::uniform_int_distribution<> distrib(1, 35); // generates numbers 1..35




std::string load_file(const char* path) {
    std::ifstream file(path);
    std::stringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

GLuint compile_shader(const char* src, GLenum type) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    char log[4096];
    glGetShaderInfoLog(shader, sizeof(log), NULL, log);
    if (log[0] != '\0') std::cerr << log << std::endl;
    if (!ok) {
        std::cerr << "Shader compilation failed -- aborting.\n";
        exit(-1);
    }
    return shader;
}


GLuint compileComputeShader(const std::string& filename) {
    // === Read shader source from file ===
    std::ifstream in(filename);
    if (!in.is_open()) {
        throw std::runtime_error("Failed to open compute shader file: " + filename);
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string sourceStr = buffer.str();
    const char* source = sourceStr.c_str();

    // === Create and compile shader ===
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    // === Check compile errors ===
    GLint success;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        GLint logLength;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);
        std::vector<char> infoLog(logLength);
        glGetShaderInfoLog(shader, logLength, nullptr, infoLog.data());
        std::cerr << "Compute Shader compilation failed:\n" << infoLog.data() << std::endl;
        throw std::runtime_error("Compute Shader compilation failed.");
    }

    // === Create program and link ===
    GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);

    // === Check linking errors ===
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    if (!success) {
        GLint logLength;
        glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLength);
        std::vector<char> infoLog(logLength);
        glGetProgramInfoLog(program, logLength, nullptr, infoLog.data());
        std::cerr << "Compute Shader linking failed:\n" << infoLog.data() << std::endl;
        throw std::runtime_error("Compute Shader linking failed.");
    }

    // === Clean up ===
    glDeleteShader(shader);

    return program;
}



GLuint create_program(const char* vsrc, const char* fsrc) {
    GLuint vert = compile_shader(vsrc, GL_VERTEX_SHADER);
    GLuint frag = compile_shader(fsrc, GL_FRAGMENT_SHADER);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vert);
    glAttachShader(prog, frag);
    glLinkProgram(prog);
    glDeleteShader(vert);
    glDeleteShader(frag);
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    char log[4096];
    glGetProgramInfoLog(prog, sizeof(log), NULL, log);
    if (log[0] != '\0') std::cerr << log << std::endl;
    if (!ok) {
        std::cerr << "Program link failed -- aborting.\n";
        exit(-1);
    }
    return prog;
}

float quad[] = {
    -1, -1, 1, -1, 1, 1,
    -1, -1, 1, 1, -1, 1,
};

float cam_speed = 8.0f;
float mouse_sensitivity = 0.003f;

// ================== Voxel struct and values ============
struct Voxel {
    uint32_t material;
};


// For loading files, need to redo tha part with OCREE support
// void loadChunkToMasterSSBO(GLuint ssbo, std::string filepath, int chunkIndex) {
//     std::ifstream in(filepath, std::ios::binary);
//     if (!in) throw std::runtime_error("Failed to open chunk file : " + filepath);

//     std::vector<uint32_t> data(CHUNK_VOXELS);
//     in.read(reinterpret_cast<char*>(data.data()), data.size() * sizeof(uint32_t));
//     in.close();

//     size_t offset = chunkIndex * CHUNK_VOXELS * sizeof(uint32_t);
//     glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
//     glBufferSubData(GL_SHADER_STORAGE_BUFFER, offset, data.size() * sizeof(uint32_t), data.data());
// }

// ================== ! Voxel struct and values ============




// FPS counter : 
const int FPS_SAMPLES = 100;
float frameTimes[FPS_SAMPLES] = {0.0f}; // initialize with zeros
int frameIndex = 0;
bool filled = false;


int main() {
    // settings.yaml lives next to the binary (build/) or in the repo root
    Settings settings;
    {
        std::ifstream probe("settings.yaml");
        if (probe.is_open()) {
            settings = loadSettings("settings.yaml");
        } else {
            probe.open("../settings.yaml");
            if (probe.is_open()) settings = loadSettings("../settings.yaml");
            else std::cerr << "[settings] settings.yaml not found, using defaults\n";
        }
    }
    WIDTH = settings.resX; HEIGHT = settings.resY;
    CHUNK_SIZE = settings.chunkSize;
    CHUNK_VOXELS = (size_t)CHUNK_SIZE * CHUNK_SIZE * CHUNK_SIZE;
    std::cout << "settings: octree_traversal=" << (settings.octreeTraversal ? "true" : "false")
              << " debug_compare=" << (settings.debugCompare ? "true" : "false")
              << " start_resolution=" << WIDTH << "x" << HEIGHT
              << " freeze_camera=" << (settings.freezeCamera ? "true" : "false")
              << " debug_steps=" << (settings.debugSteps ? "true" : "false")
              << " headless=" << ((settings.headless || getenv("SVO_HEADLESS") != nullptr) ? "true" : "false")
              << " chunk_size=" << CHUNK_SIZE << " max_steps=" << settings.maxSteps << std::endl;

    glfwInit();
    // headless: create the window hidden so the renderer can run in the
    // background (still renders every frame; Ctrl-C from the terminal stops it).
    if (settings.headless || getenv("SVO_HEADLESS") != nullptr)
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    GLFWwindow* win = glfwCreateWindow(WIDTH, HEIGHT, "ShaderDemo", NULL, NULL);
    glfwMakeContextCurrent(win);
    if (!gladLoadGL(glfwGetProcAddress)) {
        std::cerr << "Failed to initialize GLAD\n";
        return -1;
    }
    glfwSetInputMode(win, GLFW_CURSOR, GLFW_CURSOR_DISABLED);

    GLuint vao, vbo;
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);

    std::string vsrc = load_file("shaders/vertex.glsl");
    std::string fsrc = load_file("shaders/shader.glsl");
    GLuint shader = create_program(vsrc.c_str(), fsrc.c_str());

    GLint locRes = glGetUniformLocation(shader, "resolution");
    GLint locCamPos = glGetUniformLocation(shader, "camPos");
    GLint locCamRot = glGetUniformLocation(shader, "camRot");
    GLint locFOV = glGetUniformLocation(shader, "FOV");

    // Chunk world stuff == Initialization
    GLint chunkSizeLoc = glGetUniformLocation(shader, "chunkSize");
    GLint worldDimLoc = glGetUniformLocation(shader, "worldDim");

    // Visual debug cycler
    int RENDER_DEBUG = settings.debugCompare ? 2 : 0;
    // SVO_DEBUG=1 forces the step-count view (RENDER_DEBUG 1) headlessly;
    // the Down arrow key does the same interactively.
    if (getenv("SVO_DEBUG") != nullptr || settings.debugSteps) RENDER_DEBUG = 1;
    GLint RENDER_DEBUGLoc = glGetUniformLocation(shader, "RENDER_DEBUG");
    glUniform1i(RENDER_DEBUGLoc, RENDER_DEBUG);

    GLint locUseOctree = glGetUniformLocation(shader, "uUseOctree");
    GLint locMaxSteps = glGetUniformLocation(shader, "uMaxSteps");
    // NOTE: value is set per-frame in the render loop (after glUseProgram);
    // setting it here would target whatever program is bound at this point.

    glUseProgram(shader); // needed to start assigning values
    glUniform1i(chunkSizeLoc, CHUNK_SIZE);
    glUniform3i(worldDimLoc, WORLD_DIM.x, WORLD_DIM.y, WORLD_DIM.z);







    glm::vec3 camPos(-58.6984, 123.135, -19.7525);
    glm::vec2 camRot(0.561, 2.151);
    // Headless/test camera override: SVO_CAMPOS="x,y,z", SVO_CAMROT="rx,ry"
    {
        const char* cp = getenv("SVO_CAMPOS");
        if (cp) { float x, y, z; if (sscanf(cp, "%f,%f,%f", &x, &y, &z) == 3) camPos = glm::vec3(x, y, z); }
        const char* cr = getenv("SVO_CAMROT");
        if (cr) { float rx, ry; if (sscanf(cr, "%f,%f", &rx, &ry) == 2) camRot = glm::vec2(rx, ry); }
    }
    // SVO_FREEZE_CAM=1 ignores mouse/keyboard camera motion (deterministic
    // headless tests; the cursor otherwise rotates the camera per-run).
    const bool camFrozen = getenv("SVO_FREEZE_CAM") != nullptr || settings.freezeCamera;
    double lastTime = glfwGetTime();

    // Screenshot support: P key saves build/screenshot.ppm; AUTO_SHOT=***
    // captures once at frame 30 (handy for headless equivalence testing).
    int frameCount = 0;
    bool screenshotPending = false;
    const char* autoShotEnv = getenv("AUTO_SHOT");
    bool autoShot = autoShotEnv && autoShotEnv[0] == '1';

    // Mouse stuff
    double lastX = WIDTH / 2.0;
    double lastY = HEIGHT / 2.0;
    bool firstMouse = true;








    // ======= voxel SSBO =========
    GLuint voxelSSBO, octreeSSBO;

    // ===== Allocate voxel buffer =====
    glGenBuffers(1, &voxelSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, voxelSSBO);
    
    size_t per_chunk_raw_size = CHUNK_SIZE * CHUNK_SIZE * CHUNK_SIZE * sizeof(uint32_t);
    size_t total_voxel_size = TOTAL_CHUNKS * per_chunk_raw_size;
    
    glBufferData(GL_SHADER_STORAGE_BUFFER, total_voxel_size, nullptr, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, voxelSSBO);
    
    
    // ===== Allocate octree buffer =====
    glGenBuffers(1, &octreeSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, octreeSSBO);
    
    int levels = 0;
    for (int s = CHUNK_SIZE; s > 1; s >>= 1) levels++; // log2(CHUNK_SIZE), integer-safe
    size_t octree_nodes_per_chunk = (std::pow(8, levels + 1) - 1) / 7;
    size_t per_chunk_octree_size = octree_nodes_per_chunk * sizeof(uint32_t);    
    size_t total_octree_size = TOTAL_CHUNKS * per_chunk_octree_size;

    glBufferData(GL_SHADER_STORAGE_BUFFER, total_octree_size, nullptr, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, octreeSSBO); // raymarcher reads it (binding 1)

    // ===== Chunk dirty flags (SSBO binding = 2) =====
    // Start with every chunk fully dirty so the first dispatch generates everything.
    chunkFlags.assign(TOTAL_CHUNKS, CHUNK_FLAGS_ALL_DIRTY);
    glGenBuffers(1, &flagsSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, flagsSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, TOTAL_CHUNKS * sizeof(uint32_t), chunkFlags.data(), GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, flagsSSBO);

    bool LoadFromFile = false;
    // ===== Voxel creation =====
    if (LoadFromFile) {
        throw std::invalid_argument("Loading from file not implemented since sw");
        // // load all chunks to master SSBO ===== currently data.bin as debug
        // for (int z = 0; z < WORLD_DIM.z; ++z)
        // for (int y = 0; y < WORLD_DIM.y; ++y)
        // for (int x = 0; x < WORLD_DIM.x; ++x) {
        //     int chunkIndex = z * WORLD_DIM.y * WORLD_DIM.x + y * WORLD_DIM.x + x;
        //     std::string filename = "../data/chunk-" + std::to_string(x) + "-" + std::to_string(y) + "-" + std::to_string(z) + ".bin";
        //     loadChunkToMasterSSBO(masterSSBO, filename, chunkIndex);
        //     // std::cout << " Loaded \t"<<x<<",\t"<<y<<",\t"<<z << "\t"<<filename<< std::endl;
    } else {
        GLuint voxelComputeShader = compileComputeShader("shaders/voxel.glsl");
        glUseProgram(voxelComputeShader);
        glUniform3i(glGetUniformLocation(voxelComputeShader, "worldDim"), WORLD_DIM.x, WORLD_DIM.y, WORLD_DIM.z);
        glUniform1i(glGetUniformLocation(voxelComputeShader, "chunkSize"), CHUNK_SIZE);
    
        glDispatchCompute(WORLD_DIM.x, WORLD_DIM.y, WORLD_DIM.z);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    
    
        GLuint octreeComputeShader = compileComputeShader("shaders/build_octree.glsl");
        glUseProgram(octreeComputeShader);
        glUniform3i(glGetUniformLocation(octreeComputeShader, "worldDim"), WORLD_DIM.x, WORLD_DIM.y, WORLD_DIM.z);
        glUniform1i(glGetUniformLocation(octreeComputeShader, "chunkSize"), CHUNK_SIZE);
    
        glDispatchCompute(WORLD_DIM.x, WORLD_DIM.y, WORLD_DIM.z);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

        // Both compute shaders consumed + cleared their chunk's flags on the GPU;
        // mirror that state on the CPU so markChunkDirty() starts from clean.
        std::fill(chunkFlags.begin(), chunkFlags.end(), 0u);
    }
    
    std::cout << "Voxel buffer size:   " << total_voxel_size << " bytes" << std::endl;
    std::cout << "Octree buffer size:  " << total_octree_size << " bytes" << std::endl;
    

    // =========== ! voxel SSBO ============







    while (!glfwWindowShouldClose(win)) {

        glfwPollEvents();

        // std::cout << "Position : " << camPos.x << "  " << camPos.y << "  " << camPos.z << std::endl;


        double curTime = glfwGetTime();
        float dt = curTime - lastTime;
        lastTime = curTime;


        // FPS counter
        frameTimes[frameIndex] = dt;
        frameIndex = (frameIndex + 1) % FPS_SAMPLES;
        if (frameIndex == 0) filled = true;
        float sum = 0.0f;
        int count = filled ? FPS_SAMPLES : frameIndex;
        
        for (int i = 0; i < count; ++i) {
            sum += frameTimes[i];
        }
        
        float avgDt = sum / count;
        float avgFps = 1.0f / avgDt;
        
        std::cout << "Avg FPS (last " << count << "): " << avgFps << "\r" ;
        std::cout.flush();
        // !FPS counter

        // ===================== I N P U T ===============================
        
        // ==== MOUSE =====
        double xpos, ypos;
        glfwGetCursorPos(win, &xpos, &ypos);

        if (firstMouse) // First frame jump fix
        {
            lastX = xpos;
            lastY = ypos;
            firstMouse = false;
        }
    
        // Calculate the mouse's movement since the last frame
        float xoffset = xpos - lastX;
        float yoffset = ypos - lastY; // Reversed since y-coordinates go from top to bottom
    
        // Update the last position for the next frame
        lastX = xpos;
        lastY = ypos;
    
        if (!camFrozen) {
            camRot.y += xoffset * mouse_sensitivity; // Yaw
            camRot.x += yoffset * mouse_sensitivity; // Pitch
        }

        camRot.y = fmod(camRot.y, glm::two_pi<float>());
        if (camRot.y < 0.0f) {
            camRot.y += glm::two_pi<float>();
        }
    
        // Your pitch clamping is still correct and necessary
        camRot.x = glm::clamp(camRot.x, -glm::half_pi<float>() + 0.01f, glm::half_pi<float>() - 0.01f);
        // glfwSetCursorPos(win, WIDTH / 2, HEIGHT / 2);
        
        // std::cout << "Pitch (X): " << camRot.x << ", Yaw (Y): " << camRot.y << std::endl;
        // ============== !MOUSE

        glm::vec3 right(
            cos(camRot.y) * cos(camRot.x),
            sin(camRot.x),
            sin(camRot.y) * cos(camRot.x)  // ← negate if needed
        );
        glm::vec3 forward(
            sin(camRot.y), 0, -cos(camRot.y) // original
        );
        // glm::vec3 up = glm::cross(right, forward);

        glm::vec3 move(0.0f);
        float speed_multiplier = 1.0;
        if (glfwGetKey(win, GLFW_KEY_W) == GLFW_PRESS) move += glm::vec3 (forward[0], 0, forward[2]);
        if (glfwGetKey(win, GLFW_KEY_S) == GLFW_PRESS) move -= glm::vec3 (forward[0], 0, forward[2]);
        if (glfwGetKey(win, GLFW_KEY_A) == GLFW_PRESS) move -= glm::vec3 (right[0], 0, right[2]);
        if (glfwGetKey(win, GLFW_KEY_D) == GLFW_PRESS) move += glm::vec3 (right[0], 0, right[2]);
        if (glfwGetKey(win, GLFW_KEY_E) == GLFW_PRESS) move += glm::vec3 (0, 1, 0);
        if (glfwGetKey(win, GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS) speed_multiplier = 7.0f;
        if (glfwGetKey(win, GLFW_KEY_Q) == GLFW_PRESS) move -= glm::vec3 (0, 1, 0);
        if (!camFrozen && glm::length(move) > 0) camPos += glm::normalize(move) * cam_speed * dt * speed_multiplier;

        if (glfwGetKey(win, GLFW_KEY_UP) == GLFW_PRESS){ 
            RENDER_DEBUG = 0;
        }
        if (glfwGetKey(win, GLFW_KEY_DOWN) == GLFW_PRESS){ 
            RENDER_DEBUG = 1;
        }
        // M cycles debug modes: 0 = normal, 1 = step count, 2 = octree vs naive mismatch
        static int mWasDown = 0;
        int mDown = (glfwGetKey(win, GLFW_KEY_M) == GLFW_PRESS);
        if (mDown && !mWasDown) {
            RENDER_DEBUG = (RENDER_DEBUG + 1) % 3;
            std::cout << "RENDER_DEBUG=" << RENDER_DEBUG
                      << (RENDER_DEBUG == 2 ? " (magenta = octree/naive mismatch)" : "") << "\r" << std::flush;
        }
        mWasDown = mDown;

        // P saves a framebuffer screenshot (PPM)
        static int pWasDown = 0;
        int pDown = (glfwGetKey(win, GLFW_KEY_P) == GLFW_PRESS);
        if (pDown && !pWasDown) screenshotPending = true;
        pWasDown = pDown;
        if (autoShot && frameCount == 30) screenshotPending = true;
        ++frameCount;

        if (glfwGetKey(win, GLFW_KEY_ESCAPE) == GLFW_PRESS) return 0; // quit


        // std::cout <<  "Position : " << camPos.x << ", " << camPos.y << ", " << camPos.z << std::endl;
        // std::cout.flush();

        // ===================== ! I N P U T ===============================


        // Rendering
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(shader);
        glUniform2f(locRes, WIDTH, HEIGHT);
        glUniform3f(locCamPos, camPos.x, camPos.y, camPos.z);
        glUniform3f(locCamRot, camRot.x, camRot.y, 0.0);
        glUniform1i(RENDER_DEBUGLoc, RENDER_DEBUG);
        glUniform1i(locUseOctree, settings.octreeTraversal ? 1 : 0);
        glUniform1i(locMaxSteps, settings.maxSteps);
        glUniform1f(locFOV, 60.0f);
        glDrawArrays(GL_TRIANGLES, 0, 6);

        if (screenshotPending) {
            saveScreenshotPPM("screenshot.ppm", WIDTH, HEIGHT);
            screenshotPending = false;
        }





        glfwSwapBuffers(win);
    }

    glfwDestroyWindow(win);
    glfwTerminate();
}
