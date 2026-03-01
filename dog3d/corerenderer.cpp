/*
 * ============================================================
 *  Deferred Renderer  –  VCT GI + PCF/PCSS Shadows + ImGui
 * ============================================================
 *  Dependencies (install via vcpkg or your package manager):
 *    glad, glfw3, glm, assimp, stb, spdlog, entt
 *    imgui (with opengl3+glfw backends)  — NO nfd required
 *    imgui (with opengl3 + glfw backends)
 *
 *  Build example (Linux/Mac):
 *    g++ -std=c++17 deferred_renderer.cpp -o renderer \
 *        -lglfw -lGL -lassimp -ldl -lpthread \
 *        $(pkg-config --cflags --libs spdlog)          \
 *        -I<imgui_dir> <imgui_dir>/imgui.cpp           \
 *        <imgui_dir>/backends/imgui_impl_glfw.cpp      \
 *        <imgui_dir>/backends/imgui_impl_opengl3.cpp
 *
 *  NOTE: glad loader source (glad.c) must also be compiled.
 * ============================================================
 */

 // ---- Core ----
#include <iostream>
#include <string>
#include <vector>
#include <unordered_map>
#include <functional>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <memory>
#include <stdexcept>
#include <cstring>
#include <algorithm>

// ---- OpenGL stack ----
#include <glad/glad.h>
#include <GLFW/glfw3.h>

// ============================================================
//  Cross-platform file-open dialog (no NFD dependency)
//  Windows  → Win32 GetOpenFileNameA  (comdlg32)
//  Linux    → zenity / kdialog via popen
//  macOS    → osascript via popen
// ============================================================
#if defined(_WIN32) || defined(_WIN64)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <commdlg.h>
#  pragma comment(lib, "comdlg32.lib")
static std::string platformOpenDialog() {
    char buf[MAX_PATH] = {};
    OPENFILENAMEA ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = nullptr;
    ofn.lpstrFilter = "3D Models\0*.obj;*.fbx;*.gltf;*.glb;*.dae;*.3ds\0All Files\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    ofn.lpstrTitle = "Import 3D Model";
    return GetOpenFileNameA(&ofn) ? std::string(buf) : std::string{};
}
#elif defined(__APPLE__)
static std::string platformOpenDialog() {
    const char* cmd =
        "osascript -e 'POSIX path of (choose file with prompt \"Import 3D Model\""
        " of type {\"obj\",\"fbx\",\"gltf\",\"glb\",\"dae\",\"3ds\"})' 2>/dev/null";
    FILE* f = popen(cmd, "r");
    if (!f) return {};
    char buf[4096] = {};
    fgets(buf, sizeof(buf), f);
    pclose(f);
    std::string s(buf);
    if (!s.empty() && s.back() == '\n') s.pop_back();
    return s;
}
#else  // Linux
static std::string platformOpenDialog() {
    // Try zenity first, fall back to kdialog
    const char* cmd =
        "zenity --file-selection --title='Import 3D Model'"
        " --file-filter='3D Models | *.obj *.fbx *.gltf *.glb *.dae *.3ds'"
        " 2>/dev/null"
        " || kdialog --getopenfilename . '*.obj *.fbx *.gltf *.glb *.dae *.3ds'"
        " 2>/dev/null";
    FILE* f = popen(cmd, "r");
    if (!f) return {};
    char buf[4096] = {};
    fgets(buf, sizeof(buf), f);
    pclose(f);
    std::string s(buf);
    if (!s.empty() && s.back() == '\n') s.pop_back();
    return s;
}
#endif
// Stub init/quit so call-sites compile unchanged
static void dialogInit() {}
static void dialogQuit() {}

// ---- Math ----
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

// ---- Assets ----
#include <assimp/Importer.hpp>
#include <assimp/scene.h>
#include <assimp/postprocess.h>

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

// ---- Utils ----
#include <spdlog/spdlog.h>
#include <entt/entt.hpp>

// ---- ImGui ----
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

// ============================================================
//  Constants & Config
// ============================================================
static constexpr int   SCR_W = 1600;
static constexpr int   SCR_H = 900;
static constexpr int   SHADOW_RES = 2048;
static constexpr int   VOXEL_DIM = 64;   // 64^3 voxel grid (reduced from 128 for performance)
static constexpr float VOXEL_WORLD_SZ = 20.0f; // world-space half-size
static constexpr int   CSM_CASCADES = 4;

// ============================================================
//  Shader utility
// ============================================================
static GLuint compileShader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048]; glGetShaderInfoLog(s, 2048, nullptr, log);
        spdlog::error("Shader compile error: {}", log);
    }
    return s;
}
static GLuint linkProgram(const char* vs, const char* fs,
    const char* gs = nullptr,
    const char* cs = nullptr) {
    GLuint prog = glCreateProgram();
    if (cs) {
        GLuint c = compileShader(GL_COMPUTE_SHADER, cs);
        glAttachShader(prog, c); glDeleteShader(c);
    }
    else {
        GLuint v = compileShader(GL_VERTEX_SHADER, vs);
        GLuint f = compileShader(GL_FRAGMENT_SHADER, fs);
        glAttachShader(prog, v); glAttachShader(prog, f);
        glDeleteShader(v); glDeleteShader(f);
        if (gs) {
            GLuint g = compileShader(GL_GEOMETRY_SHADER, gs);
            glAttachShader(prog, g); glDeleteShader(g);
        }
    }
    glLinkProgram(prog);
    GLint ok; glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048]; glGetProgramInfoLog(prog, 2048, nullptr, log);
        spdlog::error("Program link error: {}", log);
    }
    return prog;
}
static void setUniform(GLuint p, const char* n, int    v) { glUniform1i(glGetUniformLocation(p, n), v); }
static void setUniform(GLuint p, const char* n, float  v) { glUniform1f(glGetUniformLocation(p, n), v); }
static void setUniform(GLuint p, const char* n, const glm::vec2& v) { glUniform2fv(glGetUniformLocation(p, n), 1, glm::value_ptr(v)); }
static void setUniform(GLuint p, const char* n, const glm::vec3& v) { glUniform3fv(glGetUniformLocation(p, n), 1, glm::value_ptr(v)); }
static void setUniform(GLuint p, const char* n, const glm::vec4& v) { glUniform4fv(glGetUniformLocation(p, n), 1, glm::value_ptr(v)); }
static void setUniform(GLuint p, const char* n, const glm::mat4& v) { glUniformMatrix4fv(glGetUniformLocation(p, n), 1, GL_FALSE, glm::value_ptr(v)); }

// ============================================================
//  Texture utility
// ============================================================
static GLuint loadTexture(const std::string& path, bool sRGB = true) {
    int w, h, c;
    stbi_set_flip_vertically_on_load(true);
    unsigned char* data = stbi_load(path.c_str(), &w, &h, &c, 0);
    if (!data) { spdlog::warn("Failed to load texture: {}", path); return 0; }
    GLenum ifmt = sRGB ? (c == 4 ? GL_SRGB_ALPHA : GL_SRGB) : (c == 4 ? GL_RGBA : GL_RGB);
    GLenum fmt = c == 4 ? GL_RGBA : GL_RGB;
    GLuint tex; glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, data);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    float aniso; glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &aniso);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY, aniso);
    stbi_image_free(data);
    return tex;
}

// ============================================================
//  Mesh / Material
// ============================================================
struct Vertex {
    glm::vec3 pos, normal, tangent;
    glm::vec2 uv;
};
struct Material {
    glm::vec3 albedo = glm::vec3(1.0f);
    float     metallic = 0.0f;
    float     roughness = 0.5f;
    float     ao = 1.0f;
    float     alpha = 1.0f;  // Transparency
    bool      isGlass = false;      // True glass/window: uses forward refraction pass
    bool      alphaCutout = false;  // Masked alpha (foliage, hair, cloth edges): discard in G-pass
    GLuint    albedoMap = 0;
    GLuint    normalMap = 0;
    GLuint    metallicMap = 0;
    GLuint    roughnessMap = 0;
    GLuint    aoMap = 0;
    GLuint    emissiveMap = 0;
    glm::vec3 emissive = glm::vec3(0.0f);
};
struct Mesh {
    GLuint vao = 0, vbo = 0, ebo = 0;
    GLsizei indexCount = 0;
    Material mat;
    glm::mat4 localTransform = glm::mat4(1.0f);
};

// ============================================================
//  Components (EnTT)
// ============================================================
struct TransformComponent {
    glm::vec3 position = glm::vec3(0);
    glm::vec3 rotation = glm::vec3(0); // euler degrees
    glm::vec3 scale = glm::vec3(1);
    glm::mat4 matrix() const {
        glm::mat4 m(1);
        m = glm::translate(m, position);
        m = glm::rotate(m, glm::radians(rotation.x), { 1,0,0 });
        m = glm::rotate(m, glm::radians(rotation.y), { 0,1,0 });
        m = glm::rotate(m, glm::radians(rotation.z), { 0,0,1 });
        m = glm::scale(m, scale);
        return m;
    }
};
struct ModelComponent {
    std::string path;
    std::vector<Mesh> meshes;
    std::string name = "Model";
};
struct PointLightComponent {
    glm::vec3 color = glm::vec3(1);
    float     intensity = 10.0f;
    float     radius = 10.0f;
};
struct DirectionalLightComponent {
    glm::vec3 color = glm::vec3(1, 0.95f, 0.85f);
    float     intensity = 3.0f;
    glm::vec3 direction = glm::normalize(glm::vec3(-0.5f, -1, -0.3f));
};

// ============================================================
//  Forward declarations
// ============================================================
struct Renderer;
static void processNode(aiNode* node, const aiScene* scene,
    ModelComponent& model, const std::string& dir,
    std::unordered_map<std::string, GLuint>& texCache);

// ============================================================
//  GBuffer
// ============================================================
struct GBuffer {
    GLuint fbo = 0;
    GLuint gPosition = 0, gNormal = 0, gAlbedoSpec = 0, gMRA = 0, gEmissive = 0;
    GLuint depthRBO = 0;
    void init(int w, int h) {
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        auto mkTex = [&](GLuint& t, GLenum ifmt, GLenum fmt, GLenum type, GLenum att) {
            glGenTextures(1, &t);
            glBindTexture(GL_TEXTURE_2D, t);
            glTexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, type, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glFramebufferTexture2D(GL_FRAMEBUFFER, att, GL_TEXTURE_2D, t, 0);
            };
        mkTex(gPosition, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, GL_COLOR_ATTACHMENT0);
        mkTex(gNormal, GL_RGB16F, GL_RGB, GL_HALF_FLOAT, GL_COLOR_ATTACHMENT1);
        mkTex(gAlbedoSpec, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_COLOR_ATTACHMENT2);
        mkTex(gMRA, GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE, GL_COLOR_ATTACHMENT3);
        mkTex(gEmissive, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, GL_COLOR_ATTACHMENT4);
        GLuint atts[] = {
            GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1,
            GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3,
            GL_COLOR_ATTACHMENT4
        };
        glDrawBuffers(5, atts);
        glGenRenderbuffers(1, &depthRBO);
        glBindRenderbuffer(GL_RENDERBUFFER, depthRBO);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthRBO);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            spdlog::error("GBuffer FBO incomplete!");
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    void resize(int w, int h) {
        // Delete all GPU objects then re-create at new size
        GLuint textures[] = { gPosition, gNormal, gAlbedoSpec, gMRA, gEmissive };
        glDeleteTextures(5, textures);
        glDeleteRenderbuffers(1, &depthRBO);
        glDeleteFramebuffers(1, &fbo);
        gPosition = gNormal = gAlbedoSpec = gMRA = gEmissive = depthRBO = fbo = 0;
        init(w, h);
    }
};

// ============================================================
//  Shadow (CSM)
// ============================================================
struct ShadowSystem {
    GLuint fbo = 0;
    GLuint shadowArray = 0;
    std::array<glm::mat4, CSM_CASCADES> lightSpaceMats;
    std::array<float, CSM_CASCADES>     cascadeEnds = { 8, 30, 90, 250 };

    // Per-cascade world-space texel size — used by the shader to scale bias.
    std::array<float, CSM_CASCADES> texelWorldSize = { 1,1,1,1 };

    void init() {
        glGenFramebuffers(1, &fbo);
        glGenTextures(1, &shadowArray);
        glBindTexture(GL_TEXTURE_2D_ARRAY, shadowArray);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT32F,
            SHADOW_RES, SHADOW_RES, CSM_CASCADES, 0,
            GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
        // LINEAR for hardware PCF (compare mode), NEAREST would disable it
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        float border[] = { 1,1,1,1 };
        glTexParameterfv(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BORDER_COLOR, border);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, shadowArray, 0);
        glDrawBuffer(GL_NONE); glReadBuffer(GL_NONE);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    // -------------------------------------------------------
    // PSSM practical split scheme (Engel 2006 / GPU Gems 3).
    // lambda blends between uniform and logarithmic splits:
    //   C_log = near * (far/near)^(i/N)
    //   C_uni = near + (far-near) * (i/N)
    //   C_i   = lerp(C_uni, C_log, lambda)
    // lambda=0.75 gives good coverage for typical outdoor scenes.
    // -------------------------------------------------------
    static std::array<float, CSM_CASCADES> pssmSplits(
        float nearP, float farP, float lambda = 0.75f) {
        std::array<float, CSM_CASCADES> splits;
        for (int i = 0; i < CSM_CASCADES; i++) {
            float p = (i + 1) / float(CSM_CASCADES);
            float clog = nearP * std::pow(farP / nearP, p);
            float cuni = nearP + (farP - nearP) * p;
            splits[i] = glm::mix(cuni, clog, lambda);
        }
        return splits;
    }

    void computeLightSpaceMats(const glm::vec3& lightDir,
        const glm::mat4& view,
        float fovY, float aspect,
        float nearP, float farP = 250.0f) {

        // Compute PSSM splits from actual camera near/far
        auto splits = pssmSplits(nearP, farP);
        for (int i = 0; i < CSM_CASCADES; i++) cascadeEnds[i] = splits[i];

        // Safe up vector: avoid gimbal lock when light is straight up/down
        glm::vec3 safeUp = (std::abs(lightDir.y) > 0.99f)
            ? glm::vec3(0, 0, 1) : glm::vec3(0, 1, 0);

        float prev = nearP;
        for (int i = 0; i < CSM_CASCADES; i++) {
            float curFar = cascadeEnds[i];

            // Unproject 8 frustum corners into world space
            glm::mat4 camProj = glm::perspective(fovY, aspect, prev, curFar);
            glm::mat4 invVP = glm::inverse(camProj * view);
            std::array<glm::vec3, 8> corners;
            int idx = 0;
            for (int x = 0; x < 2; x++) for (int y = 0; y < 2; y++) for (int z = 0; z < 2; z++) {
                glm::vec4 pt = invVP * glm::vec4(x ? 1.f : -1.f,
                    y ? 1.f : -1.f,
                    z ? 1.f : -1.f, 1.f);
                corners[idx++] = glm::vec3(pt) / pt.w;
            }

            // Frustum centre in world space
            glm::vec3 center(0.f);
            for (auto& c : corners) center += c;
            center /= 8.0f;

            // Light-view matrix: look from centre along -lightDir
            glm::mat4 lv = glm::lookAt(center - lightDir, center, safeUp);

            // Tight AABB of frustum corners in light space
            glm::vec3 mn(1e9f), mx(-1e9f);
            for (auto& c : corners) {
                glm::vec3 lc = glm::vec3(lv * glm::vec4(c, 1.f));
                mn = glm::min(mn, lc);
                mx = glm::max(mx, lc);
            }

            // Pull the near plane back towards the light to catch shadow casters
            // that lie behind the camera frustum (behind-camera geometry).
            // A fixed pull-back of half the cascade depth is conservative but safe.
            float cascadeDepth = mx.z - mn.z;
            mn.z -= cascadeDepth * 0.5f;

            // World-space size of one shadow texel for this cascade
            float worldUnitsPerTexel = (mx.x - mn.x) / float(SHADOW_RES);
            texelWorldSize[i] = worldUnitsPerTexel;

            // -----------------------------------------------
            // Texel snapping: quantise the ortho bounds to
            // texel-sized increments to eliminate shimmering
            // as the camera moves.  Done in light-view space.
            // -----------------------------------------------
            float snap = worldUnitsPerTexel;
            mn.x = std::floor(mn.x / snap) * snap;
            mn.y = std::floor(mn.y / snap) * snap;
            mx.x = std::floor(mx.x / snap) * snap;
            mx.y = std::floor(mx.y / snap) * snap;

            glm::mat4 lp = glm::ortho(mn.x, mx.x, mn.y, mx.y, mn.z, mx.z);
            lightSpaceMats[i] = lp * lv;
            prev = curFar;
        }
    }
};

// ============================================================
//  VCT (Voxel Cone Tracing) GI
// ============================================================
struct VCTSystem {
    GLuint voxelAlbedo = 0, voxelNormal = 0, voxelRadiance = 0;
    GLuint voxelFBO = 0;
    GLuint voxelizeProg = 0, injectProg = 0, mipmapProg = 0, traceProg = 0;
    int dim = VOXEL_DIM;
    float worldSize = VOXEL_WORLD_SZ;

    void init() {
        auto mk3D = [&](GLuint& t) {
            glGenTextures(1, &t);
            glBindTexture(GL_TEXTURE_3D, t);
            glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA16F, dim, dim, dim, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_BORDER);
            glGenerateMipmap(GL_TEXTURE_3D);
            };
        mk3D(voxelAlbedo);
        mk3D(voxelNormal);
        mk3D(voxelRadiance);

        // Framebuffer for voxelization (we render into 3D texture via image store)
        glGenFramebuffers(1, &voxelFBO);

        // --- Voxelization shader ---
        const char* voxVS = R"(
#version 460 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec3 aTangent;
layout(location=3) in vec2 aUV;
out vec3 vPos;
out vec3 vNormal;
out vec2 vUV;
uniform mat4 uModel;
void main(){
    vec4 wp = uModel * vec4(aPos,1);
    vPos    = wp.xyz;
    vNormal = normalize(mat3(transpose(inverse(uModel)))*aNormal);
    vUV     = aUV;
    gl_Position = wp;
})";
        const char* voxGS = R"(
#version 460 core
layout(triangles) in;
layout(triangle_strip, max_vertices=3) out;
in vec3 vPos[];
in vec3 vNormal[];
in vec2 vUV[];
out vec3 gPos;
out vec3 gNormal;
out vec2 gUV;
uniform float uVoxelSize;
uniform float uWorldSize;
void main(){
    vec3 edge1 = vPos[1]-vPos[0];
    vec3 edge2 = vPos[2]-vPos[0];
    vec3 n = abs(cross(edge1,edge2));
    for(int i=0;i<3;i++){
        gPos    = vPos[i];
        gNormal = vNormal[i];
        gUV     = vUV[i];
        // Project along dominant axis
        vec3 p = (vPos[i] / uWorldSize)*0.5+0.5;
        if(n.x>n.y && n.x>n.z)
            gl_Position = vec4(p.y*2-1, p.z*2-1, p.x, 1);
        else if(n.y>n.x && n.y>n.z)
            gl_Position = vec4(p.x*2-1, p.z*2-1, p.y, 1);
        else
            gl_Position = vec4(p.x*2-1, p.y*2-1, p.z, 1);
        EmitVertex();
    }
    EndPrimitive();
})";
        const char* voxFS = R"(
#version 460 core
in vec3 gPos;
in vec3 gNormal;
in vec2 gUV;
layout(rgba16f, binding=0) uniform image3D uVoxelAlbedo;
layout(rgba16f, binding=1) uniform image3D uVoxelNormal;
uniform sampler2D uAlbedoMap;
uniform vec3  uAlbedo;
uniform int   uHasAlbedoMap;
uniform float uWorldSize;
uniform int   uDim;
void main(){
    vec3 color = uHasAlbedoMap>0 ? texture(uAlbedoMap,gUV).rgb : uAlbedo;
    vec3 uvw   = (gPos/uWorldSize)*0.5+0.5;
    if(any(lessThan(uvw,vec3(0)))||any(greaterThan(uvw,vec3(1)))) return;
    ivec3 vcoord = ivec3(uvw*uDim);
    imageStore(uVoxelAlbedo, vcoord, vec4(color,1));
    imageStore(uVoxelNormal, vcoord, vec4(gNormal*0.5+0.5,1));
})";
        voxelizeProg = linkProgram(voxVS, voxFS, voxGS);

        // --- Radiance injection (compute) ---
        const char* injectCS = R"(
#version 460 core
layout(local_size_x=4,local_size_y=4,local_size_z=4) in;
layout(rgba16f, binding=0) uniform image3D uVoxelAlbedo;
layout(rgba16f, binding=1) uniform image3D uVoxelNormal;
layout(rgba16f, binding=2) uniform image3D uVoxelRadiance;
uniform vec3  uLightDir;
uniform vec3  uLightColor;
uniform float uLightIntensity;
void main(){
    ivec3 coord = ivec3(gl_GlobalInvocationID);
    vec4 albedo = imageLoad(uVoxelAlbedo, coord);
    if(albedo.a < 0.01) return;
    vec4 nrm    = imageLoad(uVoxelNormal, coord);
    vec3 N      = nrm.xyz*2-1;
    float diff  = max(dot(N, -uLightDir),0);
    vec3 radiance = albedo.rgb * uLightColor * uLightIntensity * diff;
    imageStore(uVoxelRadiance, coord, vec4(radiance, albedo.a));
})";
        injectProg = linkProgram(nullptr, nullptr, nullptr, injectCS);

        // --- Mipmap generation (compute) ---
        const char* mipCS = R"(
#version 460 core
layout(local_size_x=8,local_size_y=8,local_size_z=8) in;
layout(rgba16f) uniform image3D uSrc;
layout(rgba16f) uniform image3D uDst;
void main(){
    ivec3 dstCoord = ivec3(gl_GlobalInvocationID);
    ivec3 src = dstCoord*2;
    vec4 s = vec4(0);
    for(int x=0;x<2;x++) for(int y=0;y<2;y++) for(int z=0;z<2;z++)
        s += imageLoad(uSrc, src+ivec3(x,y,z));
    imageStore(uDst, dstCoord, s*0.125);
})";
        mipmapProg = linkProgram(nullptr, nullptr, nullptr, mipCS);

        // --- Cone trace (fullscreen, used in deferred lighting pass) ---
        // (traceProg is referenced in lighting shader directly via uniforms)
    }

    void voxelize(GLuint prog, const std::vector<entt::entity>& entities,
        entt::registry& reg) {
        // Clear voxel textures
        glClearTexImage(voxelAlbedo, 0, GL_RGBA, GL_FLOAT, nullptr);
        glClearTexImage(voxelNormal, 0, GL_RGBA, GL_FLOAT, nullptr);
        glClearTexImage(voxelRadiance, 0, GL_RGBA, GL_FLOAT, nullptr);

        glBindFramebuffer(GL_FRAMEBUFFER, voxelFBO);
        glViewport(0, 0, dim, dim);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);

        glUseProgram(voxelizeProg);
        glBindImageTexture(0, voxelAlbedo, 0, GL_TRUE, 0, GL_READ_WRITE, GL_RGBA16F);
        glBindImageTexture(1, voxelNormal, 0, GL_TRUE, 0, GL_READ_WRITE, GL_RGBA16F);
        setUniform(voxelizeProg, "uVoxelSize", worldSize * 2.0f / dim);
        setUniform(voxelizeProg, "uWorldSize", worldSize);
        setUniform(voxelizeProg, "uDim", dim);

        for (auto e : entities) {
            if (!reg.all_of<ModelComponent, TransformComponent>(e)) continue;
            auto& model = reg.get<ModelComponent>(e);
            auto& tf = reg.get<TransformComponent>(e);
            glm::mat4 M = tf.matrix();
            for (auto& mesh : model.meshes) {
                setUniform(voxelizeProg, "uModel", M * mesh.localTransform);
                setUniform(voxelizeProg, "uAlbedo", mesh.mat.albedo);
                setUniform(voxelizeProg, "uHasAlbedoMap", mesh.mat.albedoMap ? 1 : 0);
                if (mesh.mat.albedoMap) {
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, mesh.mat.albedoMap);
                    setUniform(voxelizeProg, "uAlbedoMap", 0);
                }
                glBindVertexArray(mesh.vao);
                glDrawElements(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_INT, nullptr);
            }
        }

        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_CULL_FACE);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    }

    void injectRadiance(const glm::vec3& lightDir,
        const glm::vec3& lightColor, float lightIntensity) {
        glUseProgram(injectProg);
        glBindImageTexture(0, voxelAlbedo, 0, GL_TRUE, 0, GL_READ_ONLY, GL_RGBA16F);
        glBindImageTexture(1, voxelNormal, 0, GL_TRUE, 0, GL_READ_ONLY, GL_RGBA16F);
        glBindImageTexture(2, voxelRadiance, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        setUniform(injectProg, "uLightDir", lightDir);
        setUniform(injectProg, "uLightColor", lightColor);
        setUniform(injectProg, "uLightIntensity", lightIntensity);
        glDispatchCompute(dim / 4, dim / 4, dim / 4);
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        // Generate mipmaps for cone-tracing
        glBindTexture(GL_TEXTURE_3D, voxelRadiance);
        glGenerateMipmap(GL_TEXTURE_3D);
    }
};

// ============================================================
//  Screen quad
// ============================================================
static GLuint g_quadVAO = 0, g_quadVBO = 0;
static void renderQuad() {
    if (!g_quadVAO) {
        float verts[] = {
            -1, 1, 0,1,  -1,-1, 0,0,  1, 1, 1,1,
             1,-1, 1,0,   1, 1, 1,1,  -1,-1, 0,0
        };
        glGenVertexArrays(1, &g_quadVAO);
        glGenBuffers(1, &g_quadVBO);
        glBindVertexArray(g_quadVAO);
        glBindBuffer(GL_ARRAY_BUFFER, g_quadVBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * 4, (void*)0);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * 4, (void*)(2 * 4));
    }
    glBindVertexArray(g_quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

// ============================================================
//  HDR / Bloom FBO
// ============================================================
struct PostFX {
    GLuint hdrFBO = 0, hdrColor[2] = { 0,0 }, depthRBO = 0;
    GLuint pingpongFBO[2] = { 0,0 }, pingpongColor[2] = { 0,0 };
    GLuint hdrProg = 0, blurProg = 0, bloomExtractProg = 0;
    void init(int w, int h) {
        glGenFramebuffers(1, &hdrFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, hdrFBO);
        for (int i = 0; i < 2; i++) {
            glGenTextures(1, &hdrColor[i]);
            glBindTexture(GL_TEXTURE_2D, hdrColor[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, hdrColor[i], 0);
        }
        GLuint atts[] = { GL_COLOR_ATTACHMENT0,GL_COLOR_ATTACHMENT1 };
        glDrawBuffers(2, atts);
        glGenRenderbuffers(1, &depthRBO);
        glBindRenderbuffer(GL_RENDERBUFFER, depthRBO);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthRBO);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        glGenFramebuffers(2, pingpongFBO);
        glGenTextures(2, pingpongColor);
        for (int i = 0; i < 2; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, pingpongFBO[i]);
            glBindTexture(GL_TEXTURE_2D, pingpongColor[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w / 2, h / 2, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pingpongColor[i], 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        // Bloom extract
        const char* bExtVS = R"(
#version 460 core
layout(location=0) in vec2 aPos;
layout(location=1) in vec2 aUV;
out vec2 vUV;
void main(){ vUV=aUV; gl_Position=vec4(aPos,0,1); })";
        const char* bExtFS = R"(
#version 460 core
in vec2 vUV;
out vec4 FragColor;
uniform sampler2D uHDR;
uniform float uThreshold;
void main(){
    vec3 c = texture(uHDR,vUV).rgb;
    float br = dot(c,vec3(0.2126,0.7152,0.0722));
    FragColor = br > uThreshold ? vec4(c,1) : vec4(0,0,0,1);
})";
        bloomExtractProg = linkProgram(bExtVS, bExtFS);

        // Gaussian blur
        const char* blurVS = bExtVS;
        const char* blurFS = R"(
#version 460 core
in vec2 vUV;
out vec4 FragColor;
uniform sampler2D uImage;
uniform bool uHorizontal;
const float w[5]=float[](0.227027,0.1945946,0.1216216,0.054054,0.016216);
void main(){
    vec2 texel = 1.0/vec2(textureSize(uImage,0));
    vec3 res = texture(uImage,vUV).rgb*w[0];
    for(int i=1;i<5;i++){
        vec2 off = uHorizontal ? vec2(texel.x*i,0) : vec2(0,texel.y*i);
        res += texture(uImage,vUV+off).rgb*w[i];
        res += texture(uImage,vUV-off).rgb*w[i];
    }
    FragColor=vec4(res,1);
})";
        blurProg = linkProgram(blurVS, blurFS);

        // Tonemap + combine bloom
        const char* tonemapFS = R"(
#version 460 core
in vec2 vUV;
out vec4 FragColor;
uniform sampler2D uHDR;
uniform sampler2D uBloom;
uniform float uExposure;
uniform float uGamma;
void main(){
    vec3 hdr   = texture(uHDR,vUV).rgb;
    vec3 bloom = texture(uBloom,vUV).rgb;
    hdr += bloom * 0.15;
    // ACES filmic
    vec3 x = hdr * uExposure;
    float a=2.51,b=0.03,c=2.43,d=0.59,e=0.14;
    vec3 mapped = clamp((x*(a*x+b))/(x*(c*x+d)+e),0,1);
    mapped = pow(mapped, vec3(1.0/uGamma));
    FragColor = vec4(mapped,1);
})";
        hdrProg = linkProgram(bExtVS, tonemapFS);
    }
    void renderBloom(int w, int h) {
        // Extract bright regions
        glBindFramebuffer(GL_FRAMEBUFFER, pingpongFBO[0]);
        glViewport(0, 0, w / 2, h / 2);
        glUseProgram(bloomExtractProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, hdrColor[0]);
        setUniform(bloomExtractProg, "uHDR", 0);
        setUniform(bloomExtractProg, "uThreshold", 1.0f);
        renderQuad();
        // Ping-pong blur (reduced from 10 to 6 passes)
        bool horiz = true;
        glUseProgram(blurProg);
        for (int i = 0; i < 6; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, pingpongFBO[!horiz]);
            setUniform(blurProg, "uHorizontal", (int)horiz);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, pingpongColor[horiz ? 0 : 1]);
            setUniform(blurProg, "uImage", 0);
            renderQuad();
            horiz = !horiz;
        }
    }
    void resize(int w, int h) {
        // Delete size-dependent GPU objects only (shader programs stay valid)
        glDeleteTextures(2, hdrColor);
        glDeleteRenderbuffers(1, &depthRBO);
        glDeleteFramebuffers(1, &hdrFBO);
        glDeleteTextures(2, pingpongColor);
        glDeleteFramebuffers(2, pingpongFBO);
        hdrFBO = depthRBO = 0;
        hdrColor[0] = hdrColor[1] = pingpongFBO[0] = pingpongFBO[1] = 0;
        pingpongColor[0] = pingpongColor[1] = 0;
        // Re-create FBOs at new size — re-use existing shader programs
        glGenFramebuffers(1, &hdrFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, hdrFBO);
        for (int i = 0; i < 2; i++) {
            glGenTextures(1, &hdrColor[i]);
            glBindTexture(GL_TEXTURE_2D, hdrColor[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, hdrColor[i], 0);
        }
        GLuint atts[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
        glDrawBuffers(2, atts);
        glGenRenderbuffers(1, &depthRBO);
        glBindRenderbuffer(GL_RENDERBUFFER, depthRBO);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthRBO);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glGenFramebuffers(2, pingpongFBO);
        glGenTextures(2, pingpongColor);
        for (int i = 0; i < 2; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, pingpongFBO[i]);
            glBindTexture(GL_TEXTURE_2D, pingpongColor[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w / 2, h / 2, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pingpongColor[i], 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
};

// ============================================================
//  Camera
// ============================================================
struct Camera {
    glm::vec3 pos = { 0,2,8 };
    glm::vec3 front = { 0,0,-1 };
    glm::vec3 up = { 0,1,0 };
    float yaw = -90, pitch = 0, fov = 60, speed = 5, sensitivity = 0.1f;
    bool  firstMouse = true;
    double lastX = 0, lastY = 0;
    glm::mat4 getView()  const { return glm::lookAt(pos, pos + front, up); }
    glm::mat4 getProj(float asp) const {
        return glm::perspective(glm::radians(fov), asp, 0.1f, 500.0f);
    }
    void processKeyboard(GLFWwindow* w, float dt) {
        float v = speed * dt;
        if (glfwGetKey(w, GLFW_KEY_W) == GLFW_PRESS) pos += front * v;
        if (glfwGetKey(w, GLFW_KEY_S) == GLFW_PRESS) pos -= front * v;
        if (glfwGetKey(w, GLFW_KEY_A) == GLFW_PRESS) pos -= glm::normalize(glm::cross(front, up)) * v;
        if (glfwGetKey(w, GLFW_KEY_D) == GLFW_PRESS) pos += glm::normalize(glm::cross(front, up)) * v;
        if (glfwGetKey(w, GLFW_KEY_Q) == GLFW_PRESS) pos += up * v;
        if (glfwGetKey(w, GLFW_KEY_E) == GLFW_PRESS) pos -= up * v;
    }
    void processMouse(double x, double y) {
        if (firstMouse) { lastX = x; lastY = y; firstMouse = false; }
        float dx = (float)(x - lastX) * sensitivity;
        float dy = (float)(lastY - y) * sensitivity;
        lastX = x; lastY = y;
        yaw += dx; pitch = glm::clamp(pitch + dy, -89.0f, 89.0f);
        front = glm::normalize(glm::vec3(
            cos(glm::radians(yaw)) * cos(glm::radians(pitch)),
            sin(glm::radians(pitch)),
            sin(glm::radians(yaw)) * cos(glm::radians(pitch))));
    }
};

// ============================================================
//  Asset loader (Assimp)
// ============================================================
static std::unordered_map<std::string, GLuint> g_texCache;

static GLuint loadMatTex(aiMaterial* mat, aiTextureType type,
    const std::string& dir, bool sRGB = true) {
    if (mat->GetTextureCount(type) == 0) return 0;
    aiString str;
    mat->GetTexture(type, 0, &str);

    // Normalize backslashes
    std::string rawPath = str.C_Str();
    std::replace(rawPath.begin(), rawPath.end(), '\\', '/');

    // Build candidate paths: handle absolute paths, relative paths, and common subfolders
    std::string fname = rawPath;
    auto slash = rawPath.rfind('/');
    if (slash != std::string::npos) fname = rawPath.substr(slash + 1);

    // Build stem + try common image extensions if the file isn't found as-is
    auto tryExtensions = [&](const std::string& base) -> std::string {
        if (std::filesystem::exists(base)) return base;
        // Strip existing extension and try common ones
        std::filesystem::path bp(base);
        std::string stem = (bp.parent_path() / bp.stem()).string();
        for (auto& ext : { ".png",".jpg",".jpeg",".tga",".bmp",".dds",".PNG",".JPG",".TGA" }) {
            std::string candidate = stem + ext;
            if (std::filesystem::exists(candidate)) return candidate;
        }
        return {};
        };

    std::vector<std::string> bases = {
        rawPath,                          // as-is
        dir + "/" + rawPath,              // relative to model dir
        dir + "/" + fname,               // just filename in model dir
        dir + "/textures/" + fname,      // textures/ subfolder (lowercase)
        dir + "/Textures/" + fname,      // Textures/ subfolder (uppercase)
        dir + "/maps/" + fname,           // maps/ subfolder
        dir + "/Maps/" + fname,
    };

    for (auto& base : bases) {
        // Check cache first
        auto it = g_texCache.find(base);
        if (it != g_texCache.end()) return it->second;
        // Try as-is then with extension swaps
        std::string resolved = tryExtensions(base);
        if (!resolved.empty()) {
            auto it2 = g_texCache.find(resolved);
            if (it2 != g_texCache.end()) return it2->second;
            GLuint t = loadTexture(resolved, sRGB);
            if (t) { g_texCache[base] = t; g_texCache[resolved] = t; return t; }
        }
    }

    spdlog::warn("Texture not found: '{}' (tried {} base locations)", rawPath, bases.size());
    g_texCache[rawPath] = 0;
    return 0;
}
static Mesh processMesh(aiMesh* m, const aiScene* scene,
    const std::string& dir) {
    std::vector<Vertex>    verts;
    std::vector<GLuint>    indices;
    verts.reserve(m->mNumVertices);
    for (unsigned i = 0; i < m->mNumVertices; i++) {
        Vertex v;
        v.pos = { m->mVertices[i].x,m->mVertices[i].y,m->mVertices[i].z };
        v.normal = m->HasNormals() ?
            glm::vec3(m->mNormals[i].x, m->mNormals[i].y, m->mNormals[i].z) :
            glm::vec3(0, 1, 0);
        v.tangent = m->HasTangentsAndBitangents() ?
            glm::vec3(m->mTangents[i].x, m->mTangents[i].y, m->mTangents[i].z) :
            glm::vec3(1, 0, 0);
        v.uv = m->mTextureCoords[0] ?
            glm::vec2(m->mTextureCoords[0][i].x, m->mTextureCoords[0][i].y) :
            glm::vec2(0);
        verts.push_back(v);
    }
    for (unsigned i = 0; i < m->mNumFaces; i++)
        for (unsigned j = 0; j < m->mFaces[i].mNumIndices; j++)
            indices.push_back(m->mFaces[i].mIndices[j]);

    Mesh mesh;
    mesh.indexCount = (GLsizei)indices.size();
    glGenVertexArrays(1, &mesh.vao);
    glGenBuffers(1, &mesh.vbo);
    glGenBuffers(1, &mesh.ebo);
    glBindVertexArray(mesh.vao);
    glBindBuffer(GL_ARRAY_BUFFER, mesh.vbo);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(Vertex), verts.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh.ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(GLuint), indices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, pos));
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, normal));
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, tangent));
    glEnableVertexAttribArray(3); glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, uv));
    glBindVertexArray(0);

    if (m->mMaterialIndex >= 0) {
        aiMaterial* mat = scene->mMaterials[m->mMaterialIndex];
        aiColor3D c(1, 1, 1); mat->Get(AI_MATKEY_COLOR_DIFFUSE, c);
        mesh.mat.albedo = { c.r,c.g,c.b };
        float metallic = 0, roughness = 0.5f;
        mat->Get(AI_MATKEY_METALLIC_FACTOR, metallic);
        mat->Get(AI_MATKEY_ROUGHNESS_FACTOR, roughness);
        mesh.mat.metallic = metallic;
        mesh.mat.roughness = roughness;
        mesh.mat.albedoMap = loadMatTex(mat, aiTextureType_DIFFUSE, dir, true);
        // Also try BASE_COLOR for glTF/PBR workflows
        if (!mesh.mat.albedoMap)
            mesh.mat.albedoMap = loadMatTex(mat, aiTextureType_BASE_COLOR, dir, true);
        mesh.mat.normalMap = loadMatTex(mat, aiTextureType_NORMALS, dir, false);
        if (!mesh.mat.normalMap)
            mesh.mat.normalMap = loadMatTex(mat, aiTextureType_HEIGHT, dir, false);
        mesh.mat.metallicMap = loadMatTex(mat, aiTextureType_METALNESS, dir, false);
        mesh.mat.roughnessMap = loadMatTex(mat, aiTextureType_DIFFUSE_ROUGHNESS, dir, false);
        mesh.mat.aoMap = loadMatTex(mat, aiTextureType_AMBIENT_OCCLUSION, dir, false);
        if (!mesh.mat.aoMap)
            mesh.mat.aoMap = loadMatTex(mat, aiTextureType_LIGHTMAP, dir, false);
        mesh.mat.emissiveMap = loadMatTex(mat, aiTextureType_EMISSIVE, dir, true);

        // Detect transparency / glass / alpha-cutout
        float opacity = 1.0f;
        mat->Get(AI_MATKEY_OPACITY, opacity);
        mesh.mat.alpha = opacity;

        // Check for an opacity / transparency texture (indicates masked alpha)
        bool hasOpacityTex = mat->GetTextureCount(aiTextureType_OPACITY) > 0;
        bool hasAlphaInDiff = false;
        if (mesh.mat.albedoMap) {
            // If the albedo texture was loaded with 4 channels it carries alpha
            // (stb sets c=4 for RGBA). We can't query stb after the fact, so
            // conservatively assume an opacity tex or AI_MATKEY_BLEND_FUNC flag
            // means there's an alpha channel embedded in the diffuse map.
        }
        int blendMode = 0;
        mat->Get(AI_MATKEY_BLEND_FUNC, blendMode);

        // Material name–based classification
        std::string matName = mat->GetName().C_Str();
        std::string matNameLower = matName;
        std::transform(matNameLower.begin(), matNameLower.end(), matNameLower.begin(), ::tolower);

        // True glass keywords → forward refraction pass
        bool nameIsGlass = matNameLower.find("glass") != std::string::npos ||
            matNameLower.find("window") != std::string::npos ||
            matNameLower.find("windshield") != std::string::npos ||
            matNameLower.find("windscreen") != std::string::npos;

        // Alpha-cutout keywords → G-buffer with discard (no refraction)
        bool nameIsCutout = matNameLower.find("alpha") != std::string::npos ||
            matNameLower.find("mask") != std::string::npos ||
            matNameLower.find("hair") != std::string::npos ||
            matNameLower.find("leaf") != std::string::npos ||
            matNameLower.find("foliage") != std::string::npos ||
            matNameLower.find("hood") != std::string::npos ||
            matNameLower.find("cloth") != std::string::npos;

        if (nameIsGlass) {
            // True glass: forward refractive pass
            mesh.mat.isGlass = true;
            if (mesh.mat.roughness > 0.1f && roughness == 0.5f) mesh.mat.roughness = 0.05f;
            if (mesh.mat.alpha >= 0.99f) mesh.mat.alpha = 0.15f;
            spdlog::info("Glass material: '{}' (alpha={})", matName, mesh.mat.alpha);
        }
        else if (nameIsCutout || hasOpacityTex || blendMode == aiBlendMode_Default) {
            // Alpha-masked: render in G-buffer with per-fragment discard
            mesh.mat.alphaCutout = true;
            spdlog::info("Alpha-cutout material: '{}'", matName);
        }
        else if (opacity < 0.99f) {
            // Low overall opacity but no glass name — treat as cutout (e.g. blades, straps)
            // This avoids misrouting character gear through the glass refraction pass.
            mesh.mat.alphaCutout = true;
            spdlog::info("Semi-transparent cutout material: '{}' (opacity={})", matName, opacity);
        }
    }
    return mesh;
}
static void processNode(aiNode* node, const aiScene* scene,
    ModelComponent& model, const std::string& dir,
    std::unordered_map<std::string, GLuint>&) {
    for (unsigned i = 0; i < node->mNumMeshes; i++) {
        Mesh mesh = processMesh(scene->mMeshes[node->mMeshes[i]], scene, dir);
        aiMatrix4x4& t = node->mTransformation;
        mesh.localTransform = glm::mat4(
            t.a1, t.b1, t.c1, t.d1,
            t.a2, t.b2, t.c2, t.d2,
            t.a3, t.b3, t.c3, t.d3,
            t.a4, t.b4, t.c4, t.d4);
        model.meshes.push_back(std::move(mesh));
    }
    for (unsigned i = 0; i < node->mNumChildren; i++)
        processNode(node->mChildren[i], scene, model, dir, g_texCache);
}
static bool loadModel(const std::string& path, ModelComponent& out) {
    Assimp::Importer imp;
    const aiScene* scene = imp.ReadFile(path,
        aiProcess_Triangulate |
        aiProcess_CalcTangentSpace | aiProcess_GenSmoothNormals |
        aiProcess_JoinIdenticalVertices | aiProcess_OptimizeMeshes);
    if (!scene || scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE || !scene->mRootNode) {
        spdlog::error("Assimp: {}", imp.GetErrorString());
        return false;
    }
    std::string dir = std::filesystem::path(path).parent_path().string();
    out.path = path;
    out.name = std::filesystem::path(path).filename().string();
    processNode(scene->mRootNode, scene, out, dir, g_texCache);
    spdlog::info("Loaded model: {} ({} meshes)", path, out.meshes.size());
    return true;
}

// ============================================================
//  Shaders – Geometry Pass
// ============================================================
static const char* gVS = R"(
#version 460 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec3 aTangent;
layout(location=3) in vec2 aUV;
out vec3 vFragPos;
out vec2 vUV;
out mat3 vTBN;
uniform mat4 uModel, uView, uProj;
void main(){
    vec4 wp = uModel * vec4(aPos,1);
    vFragPos = wp.xyz;
    vUV = aUV;
    vec3 N = normalize(mat3(transpose(inverse(uModel)))*aNormal);
    vec3 T = normalize(mat3(uModel)*aTangent);
    T = normalize(T - dot(T,N)*N);
    vec3 B = cross(N,T);
    vTBN = mat3(T,B,N);
    gl_Position = uProj*uView*wp;
})";

static const char* gFS = R"(
#version 460 core
in vec3 vFragPos;
in vec2 vUV;
in mat3 vTBN;
layout(location=0) out vec3 gPosition;
layout(location=1) out vec3 gNormal;
layout(location=2) out vec4 gAlbedoSpec;
layout(location=3) out vec3 gMRA;
layout(location=4) out vec4 gEmissive;
uniform sampler2D uAlbedoMap, uNormalMap, uMetallicMap, uRoughnessMap, uAOMap, uEmissiveMap;
uniform int uHasAlbedo, uHasNormal, uHasMetallic, uHasRoughness, uHasAO, uHasEmissive;
uniform vec3  uAlbedo;
uniform vec3  uEmissive;
uniform float uMetallic, uRoughness;
uniform float uAlpha;           // base material alpha (for cutout threshold)
uniform int   uAlphaCutout;     // 1 = discard fragments below threshold
void main(){
    gPosition = vFragPos;

    vec4 albedoSample = uHasAlbedo > 0 ? texture(uAlbedoMap, vUV) : vec4(uAlbedo, 1.0);
    vec3 albedo = pow(albedoSample.rgb, vec3(2.2));

    // Alpha cutout: discard transparent fragments so they don't pollute the G-buffer.
    // Threshold 0.5 works well for hard-edged masks (hood straps, blade outlines, foliage).
    if (uAlphaCutout > 0) {
        float alpha = albedoSample.a * uAlpha;
        if (alpha < 0.5) discard;
    }

    vec3 N = vTBN[2];
    if(uHasNormal>0){
        N = texture(uNormalMap,vUV).rgb*2.0-1.0;
        N = normalize(vTBN*N);
    }
    gNormal = N;
    gAlbedoSpec = vec4(albedo,1);
    float metal   = uHasMetallic  >0 ? texture(uMetallicMap  ,vUV).r : uMetallic;
    float rough   = uHasRoughness >0 ? texture(uRoughnessMap ,vUV).r : uRoughness;
    float ao      = uHasAO        >0 ? texture(uAOMap        ,vUV).r : 1.0;
    gMRA = vec3(metal,rough,ao);
    vec3 emissive = uHasEmissive>0 ? texture(uEmissiveMap,vUV).rgb : uEmissive;
    gEmissive = vec4(emissive,1);
})";

// ============================================================
//  Shaders – Shadow (CSM, geom shader for layered rendering)
// ============================================================
static const char* shadowVS = R"(
#version 460 core
layout(location=0) in vec3 aPos;
uniform mat4 uModel;
void main(){ gl_Position = uModel * vec4(aPos,1); })";

static const char* shadowGS = R"(
#version 460 core
layout(triangles) in;
layout(triangle_strip, max_vertices=12) out;
uniform mat4 uLightSpaceMats[4];
void main(){
    for(int face=0;face<4;face++){
        gl_Layer = face;
        for(int i=0;i<3;i++){
            gl_Position = uLightSpaceMats[face]*gl_in[i].gl_Position;
            EmitVertex();
        }
        EndPrimitive();
    }
})";

static const char* shadowFS = R"(
#version 460 core
void main(){})";

// ============================================================
//  Shaders – Lighting (Deferred, PBR + VCT GI + CSM Shadows)
// ============================================================
static const char* lightVS = R"(
#version 460 core
layout(location=0) in vec2 aPos;
layout(location=1) in vec2 aUV;
out vec2 vUV;
void main(){ vUV=aUV; gl_Position=vec4(aPos,0,1); })";

// lightFS is split into two raw-string pieces to stay under MSVC's ~16 KB
// string-literal limit.  They are concatenated at link time via lightFS_combined.
static const char* lightFS_a = R"(
#version 460 core
in vec2 vUV;
layout(location=0) out vec4 FragColor;
layout(location=1) out vec4 BrightColor;

uniform sampler2D   gPosition;
uniform sampler2D   gNormal;
uniform sampler2D   gAlbedoSpec;
uniform sampler2D   gMRA;
uniform sampler2D   gEmissive;
uniform sampler2DArrayShadow uShadowMap;
uniform sampler3D   uVoxelRadiance;

// Lights
struct PointLight { vec3 pos; vec3 color; float intensity; float radius; };
uniform PointLight  uPointLights[16];
uniform int         uNumPointLights;
uniform vec3        uDirLightDir;
uniform vec3        uDirLightColor;
uniform float       uDirLightIntensity;
uniform vec3        uCamPos;
uniform mat4        uLightSpaceMats[4];
uniform float       uCascadeEnds[4];
uniform mat4        uView;

// VCT
uniform float uVoxelWorldSize;
uniform int   uVoxelDim;
uniform float uVCTIndirectStrength;
uniform float uVCTSpecularStrength;
uniform bool  uEnableVCT;

const float PI = 3.14159265;

// ===========================================================
// DEW BRDF v2 - 
// ===========================================================
// Built on Dew BRDF v1, adding ideas from online sources
//   1. All v1 improvements kept (alpha^2, height-corr Smith,
//      Schlick F90, Kulla-Conty energy compensation)
//   2. Explicit Diffuse Fresnel  - independent
//      artist control over grazing diffuse brightness/tint
//   3. Explicit Retroreflection  - tunable retro-
//      reflective lobe at front-lit grazing to match MERL data
//   4. Smooth Terminator  - softens the harsh
//      Lambert NdL=0 boundary on curved surfaces
//   5. Dual Specular GGX  - blend two GGX lobes at
//      different roughness; critical for cloth, layered paint
//   6. Specular Fresnel Falloff  - expose Schlick
//      power instead of hardcoding 5.0 for Fresnel shape ctrl
// ===========================================================

// --- Uniforms for Dew BRDF artist parameters ---
// (added to lighting pass — all have sane PBR defaults)
uniform float uDewDiffFresnel;       // [0,4]    default 1.0  - grazing diffuse brightness
uniform float uDewDiffFresnelFalloff;// [0,1]    default 0.75 - speed of fresnel ramp
uniform float uDewRetro;             // [0,4]    default 1.0  - retroreflection strength
uniform float uDewRetroFalloff;      // [0,1]    default 0.75 - retroreflection falloff
uniform float uDewSmoothTerminator;  // [-1,1]   default 0.0  - terminator softness
uniform float uDewTerminatorLen;     // [0,1]    default 0.5  - terminator blend length
uniform float uDewSpecFresnelExp;    // [0,1]    default 0.5  - Schlick exponent ctrl (0.5=pow5)
uniform float uDewDualSpecRoughScale;// [1,16]   default 2.0  - 2nd lobe roughness multiplier
uniform float uDewDualSpecOpacity;   // [0,1]    default 0.0  - blend weight for 2nd lobe

// PI already defined above — do not redefine

// ----------------------------------------------------------
// Callisto h() helper: (1-cos)^(5n) * cos^(5m)
// Used to parameterise both Fresnel and retroreflection ramps
// ----------------------------------------------------------
float dew_h(float cosTheta, float n, float cosPhiFactor, float m) {
    float base1 = max(1.0 - cosTheta, 0.0);
    float base2 = max(cosPhiFactor,   0.0);
    return pow(base1, 5.0 * n) * pow(base2, 5.0 * m);
}

// Callisto-style r(x) remap: turns [0,1] range into [-1,+1] exponent modifier
float dew_r(float x) { return 2.0 * (1.0 - x); }

// ----------------------------------------------------------
// GGX NDF with alpha^2 perceptual remapping
// a2 = alpha_g^2 = roughness^4. Guard prevents division by zero
// when NdH=1 and a2=0 (perfectly smooth mirror at specular peak).
// ----------------------------------------------------------
float D_GGX_Dew(float NdH, float a2) {
    float d  = (NdH * NdH) * (a2 - 1.0) + 1.0;
    float d2 = max(d * d, 1e-10);
    return a2 / (PI * d2);
}

// ----------------------------------------------------------
// Height-Correlated Smith G2 (Heitz 2014 / Hammon 2017 fast approx)
// Returns Vis = G2 / (4*NdV*NdL) — denominator already divided out.
// a2 = alpha_g^2 = (roughness^2)^2, matching D_GGX convention.
// Clamps inside sqrt prevent NaN on perfectly smooth mirrors (a2->0).
// ----------------------------------------------------------
float V_SmithGGXCorrelated_Dew(float NdV, float NdL, float a2) {
    float GGXV = NdL * sqrt(max(NdV * NdV * (1.0 - a2) + a2, 1e-7));
    float GGXL = NdV * sqrt(max(NdL * NdL * (1.0 - a2) + a2, 1e-7));
    return 0.5 / max(GGXV + GGXL, 1e-5);
}

// ----------------------------------------------------------
// Schlick Fresnel with tunable exponent (Callisto Specular Fresnel Falloff)
// specFresnelExp in [0,1]: 0.5 => classic pow5; 0=no fresnel, 1=slower rise
// F90 is vec3 so metals can have colored grazing reflectance (tinted towards albedo).
// ----------------------------------------------------------
vec3 F_Schlick_Dew(float VdH, vec3 F0, vec3 F90, float fresnelExp) {
    float remapped = dew_r(fresnelExp);   // [0,1] -> [2, 0] power mod
    float power    = 5.0 * remapped;      // fresnelExp=0.5 -> pow5 (standard Schlick)
    power = max(power, 0.1);
    return F0 + (F90 - F0) * pow(clamp(1.0 - VdH, 0.0, 1.0), power);
}

// ----------------------------------------------------------
// Kulla-Conty energy compensation (analytical fit, no LUT)
// Restores energy lost in single-scattering GGX at high roughness
// ----------------------------------------------------------
float E_GGX_Fit(float NdV, float alpha) {
    float sqrtA = sqrt(alpha);
    float a = 1.0 - 0.28 * sqrtA * exp(-2.3 * sqrtA);
    float b = 0.45 * sqrtA * (1.0 - sqrtA);
    return clamp(a - b * (1.0 - NdV), 0.0, 1.0);
}
vec3 DewEnergyCompensation(float NdV, float NdL, vec3 F0, float alpha) {
    float Eo   = E_GGX_Fit(NdV, alpha);
    float Ei   = E_GGX_Fit(NdL, alpha);
    float Eavg = 0.5 * (Eo + Ei);
    float fms  = (1.0 - Eo) * (1.0 - Ei) / max(PI * (1.0 - Eavg), 1e-5);
    vec3  Favg = F0 + (1.0 - F0) / 21.0;
    vec3  Fms  = Favg * Favg * Eavg / max(1.0 - Favg * (1.0 - Eavg), vec3(1e-5));
    return fms * Fms;
}

// ----------------------------------------------------------
// Callisto Diffuse Fresnel
// Adds/subtracts brightness at grazing angles independently from specular Fresnel
// alpha_f = h(thetaD, r(nf), thetaH, r(mf))
// diffFresnel: strength multiplier (1=default/off)
// falloff: controls speed of the ramp
// thetaD = half-angle between L and V (diff direction angle)
// thetaH = angle between N and H
// ----------------------------------------------------------
float DewDiffuseFresnel(float NdL, float NdV, float VdH, float NdH,
                        float diffFresnel, float falloff) {
    float cosThetaD = clamp(VdH, 0.0, 1.0);          // ~ diff half angle
    float cosThetaH = clamp(NdH, 0.0, 1.0);
    float n = falloff;
    float m = falloff;
    float alpha_f = dew_h(cosThetaD, dew_r(n), cosThetaH, dew_r(m));
    // lerp(1, diffFresnel, alpha_f) — default 1 means Lambert baseline unchanged
    return mix(1.0, diffFresnel, alpha_f);
}

// ----------------------------------------------------------
// Callisto Retroreflection
// Brightens the region where L and V are close (front-lit edges)
// alpha_r = h(thetaH, r(nr), thetaD, r(mr))
// ----------------------------------------------------------
float DewRetroReflection(float NdL, float NdV, float VdH, float NdH,
                         float retro, float falloff) {
    float cosThetaH = clamp(NdH, 0.0, 1.0);
    float cosThetaD = clamp(VdH, 0.0, 1.0);
    float n = falloff;
    float m = falloff;
    float alpha_r = dew_h(cosThetaH, dew_r(n), cosThetaD, dew_r(m));
    return mix(1.0, retro, alpha_r);
}

// ----------------------------------------------------------
// Callisto Smooth Terminator
// Softens the harsh NdL=0 boundary
// alpha_s = 1-(1-thetaD)^3 * (1-(1-thetaH)^3)
// c2(thetaI) = lerp(1, smoothstep(0, alpha_s, p), saturate(cosTheta * o))
// ----------------------------------------------------------
float DewSmoothTerminator(float NdL, float NdV, float VdH, float NdH,
                           float strength, float length_param) {
    // When strength==0 (default), return 1.0 (no-op — pure Lambert NdL from caller).
    if (strength <= 0.0) return 1.0;
    float cosThetaD = clamp(VdH, 0.0, 1.0);
    float cosThetaH = clamp(NdH, 0.0, 1.0);
    // alpha_s widens at grazing (cosThetaD->0) and narrows toward specular peak
    float alpha_s   = 1.0 - pow(1.0 - cosThetaD, 3.0) * (1.0 - pow(1.0 - cosThetaH, 3.0));
    float blended   = smoothstep(0.0, max(alpha_s, 0.001), length_param);
    // NdL is the terminator mask — blend smoothed NdL vs hard NdL by strength
    float c2        = mix(1.0, blended, clamp(strength, 0.0, 1.0));
    return c2;
}
)";  // end lightFS_a  (split here to stay under MSVC 16 KB string-literal limit)

static const char* lightFS_a2 = R"(
// ----------------------------------------------------------
// Fresnel for IBL ambient (roughness-aware Schlick)
// ----------------------------------------------------------
vec3 fresnelSchlickRoughness(float cosT, vec3 F0, float r) {
    return F0 + (max(vec3(1.0 - r), F0) - F0) * pow(clamp(1.0 - cosT, 0.0, 1.0), 5.0);
}

// ----------------------------------------------------------
// Analytical environment BRDF approximation
// Combines Karis 2014 fit with Lazarov 2013 correction for
// improved accuracy at low roughness and grazing angles.
// Returns vec2(scale, bias) such that specular_env = envColor * (F0*scale + bias)
// ----------------------------------------------------------
vec2 EnvBRDFApprox(float NdV, float roughness) {
    // Lazarov 2013 / Respawn fit — more accurate than plain Karis at
    // low roughness and low NdV (avoids the dark ring on smooth metals)
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572,  0.022);
    const vec4 c1 = vec4( 1.0,  0.0425,  1.04,  -0.04 );
    vec4 r  = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NdV)) * r.x + r.y;
    vec2  AB   = vec2(-1.04, 1.04) * a004 + r.zw;
    // Correction: clamp scale so energy never exceeds 1 (avoids white-out on mirrors)
    AB.x = max(AB.x, 0.0);
    AB.y = max(AB.y, 0.0);
    return AB;
}

// ----------------------------------------------------------
// Specular horizon occlusion (Lagarde & de Rousiers, SIGGRAPH 2014)
// Attenuates environment specular when the reflection direction
// dips below the surface — avoids unphysical light from below horizon.
// ----------------------------------------------------------
float horizonSpecularOcclusion(vec3 R, vec3 N) {
    float horizon = clamp(1.0 + dot(R, N), 0.0, 1.0);
    return horizon * horizon;
}

// ----------------------------------------------------------
// Specular micro-occlusion from AO (McAuley 2012)
// Darkens specular in proportion to AO and roughness.
// At high roughness, AO occludes specular; at low roughness, less so.
// ----------------------------------------------------------
float specularMicroOcclusion(float ao, float roughness) {
    // Remap AO: rough surfaces are more occluded in specular
    return pow(ao, 1.0 + (1.0 - roughness) * 3.0);
}

// ----------------------------------------------------------
// Analytical ambient sky / env colour from the scene's
// directional-light colour+direction as a cheap stand-in for an IBL probe.
// Upper hemisphere = warm sky; lower = dark ground.
// ----------------------------------------------------------
// ----------------------------------------------------------
// Analytical ambient irradiance — improved multi-bounce sky model.
//
// Models three contributions:
//   1. Sky hemisphere: dual-lobe gradient (zenith/horizon/ground)
//      with physically-based Rayleigh scattering color shift.
//   2. Indirect sun: wrap-lighting bleeds below the terminator.
//   3. Ambient floor: simulates multi-bounce fill light.
//
// The sky color automatically reddens near the horizon (scatter path
// length increases) and blues near zenith — matches real outdoor lighting.
// ----------------------------------------------------------
vec3 analyticalEnvDiffuse(vec3 N) {
    float upness    = clamp(N.y * 0.5 + 0.5, 0.0, 1.0);       // 0=ground, 1=zenith
    float sunLum    = max(uDirLightIntensity * 0.07, 0.015);

    // Zenith: slightly blue-shifted (short-path, less scattering)
    vec3  zenith    = uDirLightColor * sunLum * vec3(0.82, 0.90, 1.05);
    // Horizon: yellowed/reddened (long scatter path at horizon)
    vec3  horizon   = uDirLightColor * sunLum * vec3(1.05, 0.95, 0.80);
    // Ground bounce: warm-tinted (reflects ground/vegetation)
    vec3  ground    = zenith * vec3(0.55, 0.50, 0.38);

    // Dual-zone gradient: zenith->horizon then horizon->ground
    // smoothstep gives a more natural sky dome falloff than linear
    float h2z       = smoothstep(0.0, 0.5, upness);   // horizon-to-zenith
    float g2h       = smoothstep(0.0, 0.5, upness + 0.5); // ground-to-horizon (offset)
    vec3  skyIrr    = mix(ground, mix(horizon, zenith, h2z), g2h);

    // Indirect sun: cosine wrap lighting bleeds a little below the terminator
    // (simulates single-bounce sky scattering around the shadow terminator)
    float sunWrap   = 0.15;
    float NdSun     = max(dot(N, -uDirLightDir) + sunWrap, 0.0) / (1.0 + sunWrap);
    float sunFadeUp = clamp(N.y * 0.5 + 0.85, 0.0, 1.0); // less sun bounce on underside
    vec3  sunIrr    = uDirLightColor * (uDirLightIntensity * 0.045) * NdSun * sunFadeUp;

    // Minimum ambient floor — multi-bounce fill, prevents completely black surfaces
    vec3  minAmb    = uDirLightColor * max(uDirLightIntensity * 0.012, 0.004);

    return max(skyIrr + sunIrr, minAmb);
}

// ----------------------------------------------------------
// Analytical specular environment — improved physically-based model.
//
// Contributions:
//   1. Sun specular lobe:  GGX-shaped exponent with proper energy
//      normalization.  Roughness² remapping matches GGX BRDF width.
//   2. Sky dome ambient:   Rayleigh-tinted, roughness-weighted.
//      Rough surfaces see the full hemisphere; smooth see mainly the sun.
//   3. Horizon glow:       Adds a warm atmospheric scatter at horizon
//      for reflections that graze the surface.
//   4. Ground occlusion:   Darkens downward reflections (no sky below).
//
// Sun color reddens at low elevation angles (longer scatter path).
// ----------------------------------------------------------
vec3 analyticalEnvSpecular(vec3 R, float roughness) {
    float alpha       = roughness * roughness;
    float alpha2      = alpha * alpha;

    // Sun lobe — GGX-matching exponent, normalized for energy conservation
    float lobeExp     = max(2.0 / max(alpha2, 0.001) - 2.0, 0.0);
    lobeExp           = min(lobeExp, 8192.0);
    float sunDot      = max(dot(R, -uDirLightDir), 0.0);
    float sunRefl     = pow(sunDot, lobeExp);
    // Physically-correct normalization: (n+2)/(2*PI) for Blinn-style, GGX-approx
    float sunNorm     = (lobeExp + 2.0) / (2.0 * PI);
    // At low sun elevation, light path is longer → redder color
    float sunElev     = clamp(-uDirLightDir.y, -1.0, 1.0); // -1=setting, 1=overhead
    float redness     = clamp(1.0 - sunElev, 0.0, 1.0);
    vec3  sunTint     = mix(vec3(1.0, 1.0, 0.95), vec3(1.0, 0.65, 0.30), redness * 0.6);
    vec3  sunSpec     = uDirLightColor * sunTint * uDirLightIntensity
                        * sunRefl * sunNorm
                        * (1.0 - alpha2) * 0.22;  // energy-conserving scale

    // Sky dome ambient: zenith is blue-shifted (Rayleigh), rough mats see more
    float skyLum      = max(uDirLightIntensity * 0.045, 0.008);
    // Rayleigh sky color: bluer at zenith, warmer toward horizon
    float rUp         = clamp(R.y * 0.5 + 0.5, 0.0, 1.0);
    vec3  skyZenith   = uDirLightColor * vec3(0.78, 0.88, 1.08);
    vec3  skyHorizon  = uDirLightColor * vec3(1.02, 0.94, 0.82);
    vec3  skyColor    = mix(skyHorizon, skyZenith, rUp);
    // Rough surfaces see the whole sky; smooth ones mostly see the directional sun
    vec3  skyAmb      = skyColor * skyLum * mix(0.3, 1.0, roughness);

    // Horizon glow: warm scatter band near R.y == 0
    float horizGlow   = exp(-abs(R.y) * 6.0) * (1.0 - roughness * 0.5);
    vec3  horizColor  = uDirLightColor * vec3(1.05, 0.88, 0.65)
                        * max(uDirLightIntensity * 0.03, 0.005) * horizGlow;

    // Ground occlusion: reflections below horizon receive no sky
    float horizonW    = clamp(R.y * 0.5 + 0.5, 0.0, 1.0);
    float horizonFade = mix(0.08, 1.0, horizonW * horizonW);

    return (sunSpec + skyAmb + horizColor) * horizonFade;
}
)";  // end lightFS_a2

static const char* lightFS_b = R"(
// ----------------------------------------------------------
// Main DEW BRDF v2 evaluation
// ----------------------------------------------------------
vec3 calcPBR(vec3 N, vec3 V, vec3 L, vec3 lColor,
             vec3 albedo, float metallic, float roughness) {

    vec3  H    = normalize(V + L);
    float NdL  = max(dot(N, L), 0.0);
    float NdV  = max(dot(N, V), 1e-4);
    float NdH  = max(dot(N, H), 0.0);
    float VdH  = max(dot(V, H), 0.0);

    // Perceptual roughness remapping: alpha_g = roughness^2, alpha_g^2 = roughness^4
    float alpha  = roughness * roughness;          // alpha_g (used by Kulla-Conty)
    float alpha2 = max(alpha * alpha, 1e-6);       // alpha_g^2 (used by D and Vis)

    // F0: dielectric base 0.04, lerped to albedo for metals
    vec3  F0  = mix(vec3(0.04), albedo, metallic);
    // F90: fully reflective white for dielectrics; metals reflect their own color at grazing.
    // Using vec3 so colored metals get correct tinted grazing highlight.
    vec3  F90 = mix(vec3(1.0), albedo, metallic);

    // ----- PRIMARY SPECULAR LOBE -----
    float D1   = D_GGX_Dew(NdH, alpha2);
    float Vis1 = V_SmithGGXCorrelated_Dew(NdV, NdL, alpha2);
    vec3  F1   = F_Schlick_Dew(VdH, F0, F90, uDewSpecFresnelExp);
    vec3  spec = D1 * Vis1 * F1;

    // ----- DUAL SPECULAR (Callisto) -----
    // Additive weighted blend: adds a broader/narrower secondary lobe rather than
    // replacing the primary (mix() at opacity=1 would kill the primary lobe entirely).
    if (uDewDualSpecOpacity > 0.001) {
        float rough2  = clamp(roughness * uDewDualSpecRoughScale, 0.0, 1.0);
        float alpha2b = max(pow(rough2, 4.0), 1e-6);
        float D2    = D_GGX_Dew(NdH, alpha2b);
        float Vis2  = V_SmithGGXCorrelated_Dew(NdV, NdL, alpha2b);
        vec3  F2    = F_Schlick_Dew(VdH, F0, F90, uDewSpecFresnelExp);
        vec3  spec2 = D2 * Vis2 * F2;
        // Additive: secondary lobe is weighted in, primary lobe is scaled down to
        // maintain approximate energy: result ~ (1-w)*spec + w*spec2
        spec = spec * (1.0 - uDewDualSpecOpacity) + spec2 * uDewDualSpecOpacity;
    }

    // ----- KULLA-CONTY ENERGY COMPENSATION -----
    // Restores energy lost to multiple-scattering in single-scatter GGX.
    // Gate by NdL: at dark terminator there's no incoming light to compensate.
    vec3 msComp = vec3(0.0);
    if (NdL > 0.0) {
        msComp = DewEnergyCompensation(NdV, NdL, F0, alpha);
    }
    spec += msComp;

    // ----- DIFFUSE (Lambert baseline + Callisto modifiers) -----
    float c1_fresnel = DewDiffuseFresnel(NdL, NdV, VdH, NdH,
                                          uDewDiffFresnel, uDewDiffFresnelFalloff);
    float c1_retro   = DewRetroReflection(NdL, NdV, VdH, NdH,
                                           uDewRetro, uDewRetroFalloff);
    float c1 = c1_fresnel * c1_retro;

    // c2 = smooth terminator — only applied to diffuse.
    // Specular has its own geometric shadowing via Smith G2 (Vis term),
    // so applying c2 to spec would double-darken the terminator.
    float c2 = DewSmoothTerminator(NdL, NdV, VdH, NdH,
                                    uDewSmoothTerminator, uDewTerminatorLen);

    // Diffuse weight: energy-conserving complement of specular Fresnel
    vec3  kD_direct = (1.0 - F1) * (1.0 - metallic);
    vec3  diff = kD_direct * (albedo / PI) * c1;

    // Apply NdL to everything; smooth terminator only to diffuse
    return (diff * (NdL * c2) + spec * NdL) * lColor;
}

// ---- CSM Shadow — Poisson PCF + cascade-scaled bias + cascade blend ----
//
// Improvements over the old fixed 3x3 box PCF:
//   1. 16-sample rotated Poisson disc — soft, natural penumbra, no boxy edges
//   2. Per-cascade bias scaled by texel world size — no acne on far cascades
//   3. Cascade blend zone (10% of cascade range) — eliminates seam at transitions
//   4. Resolution-independent: uses textureSize() not a hardcoded constant
//
// uCascadeTexelSize[i] is the world-space size of one shadow texel for cascade i,
// computed CPU-side from the fitted ortho width / SHADOW_RES.

uniform float uCascadeTexelSize[4];

// Poisson disc offsets (16 samples, pre-rotated for good coverage)
const vec2 POISSON[16] = vec2[](
    vec2(-0.94201624,  -0.39906216),
    vec2( 0.94558609,  -0.76890725),
    vec2(-0.09418410,  -0.92938870),
    vec2( 0.34495938,   0.29387760),
    vec2(-0.91588581,   0.45771432),
    vec2(-0.81544232,  -0.87912464),
    vec2(-0.38277543,   0.27676845),
    vec2( 0.97484398,   0.75648379),
    vec2( 0.44323325,  -0.97511554),
    vec2( 0.53742981,  -0.47373420),
    vec2(-0.26496911,  -0.41893023),
    vec2( 0.79197514,   0.19090188),
    vec2(-0.24188840,   0.99706507),
    vec2(-0.81409955,   0.91437590),
    vec2( 0.19984126,   0.78641367),
    vec2( 0.14383161,  -0.14100790)
);

// Interleaved gradient noise for per-pixel Poisson rotation (reduces banding)
float shadowNoise(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

float pcfShadow(vec3 projCoords, float layer, float bias) {
    // diskRadius: spread in texels. 2.5 gives soft natural penumbra without over-blur.
    const float diskRadius = 2.5;
    vec2  invRes = vec2(1.0) / vec2(textureSize(uShadowMap, 0).xy);

    // Per-pixel rotation to break up Poisson pattern into noise instead of structure
    float angle = shadowNoise(gl_FragCoord.xy) * 6.28318;
    float cosA  = cos(angle), sinA = sin(angle);
    mat2  rot   = mat2(cosA, sinA, -sinA, cosA);

    float shadow = 0.0;
    for (int i = 0; i < 16; i++) {
        vec2 offset = rot * POISSON[i] * diskRadius * invRes;
        shadow += texture(uShadowMap,
            vec4(projCoords.xy + offset, layer, projCoords.z - bias));
    }
    return shadow / 16.0;
}

float getShadow(vec3 fragPos, vec3 N) {
    vec4  fragViewPos = uView * vec4(fragPos, 1.0);
    float depth       = abs(fragViewPos.z);

    // Select cascade: find first cascade whose end exceeds fragment depth
    int layer = 3;
    for (int i = 0; i < 4; i++) {
        if (depth < uCascadeEnds[i]) { layer = i; break; }
    }

    vec4  lsPos      = uLightSpaceMats[layer] * vec4(fragPos, 1.0);
    vec3  projCoords = lsPos.xyz / lsPos.w * 0.5 + 0.5;

    // Bias scales with cascade texel world size to prevent acne on all cascades
    float NdL  = max(dot(N, -uDirLightDir), 0.0);
    float bias = max(uCascadeTexelSize[layer] * 0.003 * (1.0 - NdL),
                     uCascadeTexelSize[layer] * 0.0003);

    float shadow = pcfShadow(projCoords, float(layer), bias);

    // --- Cascade blend: cross-fade samples from the next cascade near the boundary ---
    // Blend zone = last 15% of the current cascade range
    if (layer < 3) {
        float cascadeStart = (layer == 0) ? 0.0 : uCascadeEnds[layer - 1];
        float cascadeRange = uCascadeEnds[layer] - cascadeStart;
        float blendStart   = cascadeStart + cascadeRange * 0.85;
        float blendFactor  = smoothstep(blendStart, uCascadeEnds[layer], depth);

        if (blendFactor > 0.0) {
            int nextLayer     = layer + 1;
            vec4  lsPos2      = uLightSpaceMats[nextLayer] * vec4(fragPos, 1.0);
            vec3  projCoords2 = lsPos2.xyz / lsPos2.w * 0.5 + 0.5;
            float bias2 = max(uCascadeTexelSize[nextLayer] * 0.003 * (1.0 - NdL),
                              uCascadeTexelSize[nextLayer] * 0.0003);
            float shadow2 = pcfShadow(projCoords2, float(nextLayer), bias2);
            shadow = mix(shadow, shadow2, blendFactor);
        }
    }

    return shadow;
}

// ---- VCT cone trace ----
vec4 coneTrace(vec3 origin, vec3 dir, float aperture, float maxDist){
    vec4 acc = vec4(0);
    float dist = 0.1;
    while(dist < maxDist && acc.a < 0.95){
        float diam = max(dist*aperture, 1.0/uVoxelDim);
        float lod  = log2(diam*uVoxelDim);
        vec3  uvw  = (origin + dir*dist)/(uVoxelWorldSize*2) + 0.5;
        if(any(lessThan(uvw,vec3(0)))||any(greaterThan(uvw,vec3(1)))) break;
        vec4  samp = textureLod(uVoxelRadiance, uvw, lod);
        acc += (1-acc.a)*samp;
        dist += diam;
    }
    return acc;
}
vec3 vctDiffuse(vec3 pos, vec3 N){
    vec3 T=normalize(cross(N,vec3(0,1,0)+vec3(0.001)));
    vec3 B=cross(N,T);
    const float aperture=0.57735;
    vec4 gi=vec4(0);
    // 5-cone hemisphere sampling
    gi+=coneTrace(pos+N*0.02, N, aperture, 3.0);
    gi+=0.707*coneTrace(pos+N*0.02, normalize(N+T),   aperture, 3.0);
    gi+=0.707*coneTrace(pos+N*0.02, normalize(N-T),   aperture, 3.0);
    gi+=0.707*coneTrace(pos+N*0.02, normalize(N+B),   aperture, 3.0);
    gi+=0.707*coneTrace(pos+N*0.02, normalize(N-B),   aperture, 3.0);
    return gi.rgb*(1.0/(1+4*0.707));
}
vec3 vctSpecular(vec3 pos, vec3 R, float roughness){
    // Aperture maps roughness to cone half-angle.
    // tan(roughness * PI/2) grows too fast at high roughness;
    // use a perceptual remap: aperture ~ alpha = roughness^2
    // clamped to a physically reasonable cone opening.
    float alpha   = roughness * roughness;
    float aperture = clamp(alpha * 1.2, 0.02, 1.0);
    vec4 gi = coneTrace(pos+R*0.05, R, aperture, 5.0);
    return gi.rgb;
}
)";  // end lightFS_b

static const char* lightFS_c = R"(
void main(){
    vec3  fragPos  = texture(gPosition,vUV).rgb;
    vec3  N        = normalize(texture(gNormal,vUV).rgb);
    vec4  albedoA  = texture(gAlbedoSpec,vUV);
    vec3  albedo   = albedoA.rgb;
    vec3  mra      = texture(gMRA,vUV).rgb;
    float metallic = mra.r, roughness= mra.g, ao = mra.b;
    vec3  emissive = texture(gEmissive,vUV).rgb;
    vec3  V        = normalize(uCamPos - fragPos);

    // Directional light
    vec3 L = normalize(-uDirLightDir);
    float shadow = getShadow(fragPos, N);
    vec3 Lo = calcPBR(N,V,L, uDirLightColor*uDirLightIntensity, albedo, metallic, roughness) * shadow;

    // Point lights — physically correct inverse-square attenuation with
    // smooth windowing (Frostbite/UE4 style).  No constant bias: the window
    // function already ensures the contribution reaches zero at the radius.
    for(int i=0;i<uNumPointLights;i++){
        vec3 lv = uPointLights[i].pos - fragPos;
        float dist = length(lv);
        if(dist > uPointLights[i].radius) continue;
        vec3  Lp  = lv / dist;
        // Pure inverse-square (no offset bias — bias breaks physical falloff)
        float att = 1.0 / max(dist * dist, 0.0001);
        // Windowing: smoothly ramps to 0 at the radius boundary
        float rRatio = dist / uPointLights[i].radius;
        float win = pow(max(1.0 - rRatio * rRatio * rRatio * rRatio, 0.0), 2.0);
        Lo += calcPBR(N, V, Lp,
            uPointLights[i].color * uPointLights[i].intensity,
            albedo, metallic, roughness) * att * win;
    }

    // --- Ambient / Environmental lighting (split-sum IBL) ---
    vec3  F0_amb  = mix(vec3(0.04), albedo, metallic);
    float NdV_c   = max(dot(N, V), 0.001);
    vec3  kS_amb  = fresnelSchlickRoughness(NdV_c, F0_amb, roughness);
    // kD: energy not taken by specular, zero for metals
    vec3  kD_amb  = (1.0 - kS_amb) * (1.0 - metallic);
    vec3  R_amb   = reflect(-V, N);

    // Env BRDF split-sum (Karis 2014 fit).
    // specScale = F0 * scale + bias; clamped to [0,1] per channel.
    vec2  envBRDF  = EnvBRDFApprox(NdV_c, roughness);
    vec3  specScale = clamp(F0_amb * envBRDF.x + vec3(envBRDF.y), vec3(0.0), vec3(1.0));

    vec3 envDiff, envSpec;
    if (uEnableVCT) {
        // Full VCT cone-traced GI
        envDiff = vctDiffuse(fragPos, N) * uVCTIndirectStrength;
        envSpec = vctSpecular(fragPos, R_amb, roughness) * uVCTSpecularStrength;
    } else {
        // Analytical sky/sun fallback
        envDiff = analyticalEnvDiffuse(N);
        envSpec = analyticalEnvSpecular(R_amb, roughness);
    }

    // Final ambient: energy-conserving split-sum.
    // kD_amb already accounts for Fresnel at NdV, so kD+kS ≤ 1 at all angles.
    //
    // Specular is modulated by:
    //   1. horizonSpecularOcclusion: kills reflections below surface horizon
    //   2. specularMicroOcclusion:   AO darkens high-freq specular at high roughness
    //   3. specScale from envBRDF:   energy-conserving F0/F90 split
    float horizOcc  = horizonSpecularOcclusion(R_amb, N);
    float specAO    = specularMicroOcclusion(ao, roughness);
    vec3 ambient = kD_amb * envDiff * albedo * ao
                 + envSpec * specScale * horizOcc * specAO;

    vec3 color = Lo + ambient + emissive;
    FragColor  = vec4(color,1);
    float br   = dot(color, vec3(0.2126,0.7152,0.0722));
    BrightColor = br > 1.0 ? vec4(color,1) : vec4(0,0,0,1);
})";

// ============================================================
//  Shaders – Glass / Transparent forward pass (v2 - PBR quality)
// ============================================================
static const char* glassVS = R"(
#version 460 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec3 aTangent;
layout(location=3) in vec2 aUV;
out vec3 vFragPos;
out vec3 vNormal;
out vec3 vTangent;
out vec2 vUV;
out float vViewDist;
uniform mat4 uModel, uView, uProj;
uniform vec3 uCamPos;
void main(){
    vec4 wp = uModel * vec4(aPos,1);
    vFragPos  = wp.xyz;
    vNormal   = normalize(mat3(transpose(inverse(uModel)))*aNormal);
    vTangent  = normalize(mat3(uModel)*aTangent);
    vUV       = aUV;
    vViewDist = length(uCamPos - wp.xyz);
    gl_Position = uProj*uView*wp;
})";

static const char* glassFS = R"(
#version 460 core
in vec3 vFragPos;
in vec3 vNormal;
in vec3 vTangent;
in vec2 vUV;
in float vViewDist;
out vec4 FragColor;

uniform vec3  uAlbedo;
uniform float uAlpha;
uniform float uRoughness;
uniform float uGlassThickness;     // world-space estimated thickness for Beer's law
uniform float uChromaticAberr;     // chromatic aberration strength [0..1]
uniform float uIOR;                // index of refraction (1.5 = glass)
uniform vec3  uCamPos;
uniform vec3  uDirLightDir;
uniform vec3  uDirLightColor;
uniform float uDirLightIntensity;
uniform int   uNumPointLights;
struct PointLight { vec3 pos; vec3 color; float intensity; float radius; };
uniform PointLight uPointLights[16];
uniform sampler2D uSceneColor;
uniform sampler2D uAlbedoMap;
uniform int   uHasAlbedo;
uniform vec2  uScreenSize;
uniform sampler3D uVoxelRadiance;   // for env reflection
uniform float uVoxelWorldSize;
uniform int   uVoxelDim;

const float PI = 3.14159265;

// GGX NDF
float D_GGX(float NdH, float a2){
    float d = NdH*NdH*(a2-1.0)+1.0;
    return a2/(PI*d*d);
}
// Schlick-GGX Vis
float V_SmithGGX(float NdV, float NdL, float a2){
    float gv = NdL*sqrt(NdV*NdV*(1.0-a2)+a2);
    float gl = NdV*sqrt(NdL*NdL*(1.0-a2)+a2);
    return 0.5/max(gv+gl,1e-5);
}
// Schlick Fresnel
float F_Schlick(float VdH, float F0){
    return F0+(1.0-F0)*pow(clamp(1.0-VdH,0.0,1.0),5.0);
}

// Cheap env sample from voxel cone
vec3 sampleEnv(vec3 dir, float roughness){
    float lod = roughness * 4.0;
    vec3 uvw  = dir*0.5+0.5;
    if(any(lessThan(uvw,vec3(0)))||any(greaterThan(uvw,vec3(1)))) return vec3(0.05);
    return textureLod(uVoxelRadiance, uvw, lod).rgb;
}

void main(){
    vec3 N = normalize(vNormal);
    if (!gl_FrontFacing) N = -N;
    vec3 V    = normalize(uCamPos - vFragPos);
    float NdV = max(dot(N,V), 0.001);

    // --- Tint ---
    vec3 tint = uHasAlbedo > 0 ? texture(uAlbedoMap, vUV).rgb : uAlbedo;
    if (dot(tint, vec3(0.333)) > 0.88) tint = vec3(0.80, 0.88, 0.95);

    // --- Beer-Lambert absorption (colour tint strengthens with thickness) ---
    // absorption coefficients: glass absorbs red/green less than short wavelengths
    vec3 absorb = vec3(0.05, 0.03, 0.02); // per-unit absorption
    float thick = uGlassThickness / max(NdV, 0.1); // apparent thickness
    vec3 beerTransmit = exp(-absorb * thick) * tint;

    // --- Fresnel (glass IoR ~1.5, F0 ~ 0.04) ---
    float F0_scalar = pow((uIOR - 1.0)/(uIOR + 1.0), 2.0);
    float fresnel   = F_Schlick(NdV, F0_scalar);
    float baseOpacity  = clamp(uAlpha, 0.08, 0.5);
    float finalAlpha   = clamp(baseOpacity + fresnel * 0.6, 0.08, 0.95);

    // --- Screen-space refraction with chromatic aberration ---
    vec2 screenUV  = gl_FragCoord.xy / uScreenSize;
    float iorRatio = 1.0/uIOR;
    vec3  refractDir = refract(-V, N, iorRatio);
    // Project refract direction to screen offset (scale by distance for plausibility)
    float distScale  = min(vViewDist * 0.002, 0.05);
    vec2  refractOff = refractDir.xy * (0.015 + distScale) * (1.0 - uRoughness*0.7);

    // Chromatic aberration: shift R and B channels slightly
    float caStr = uChromaticAberr * 0.006 * (1.0 - uRoughness);
    vec2 offR = refractOff + N.xy * caStr;
    vec2 offG = refractOff;
    vec2 offB = refractOff - N.xy * caStr;
    vec3 sceneR = texture(uSceneColor, clamp(screenUV+offR, vec2(0.001), vec2(0.999))).rgb;
    vec3 sceneG = texture(uSceneColor, clamp(screenUV+offG, vec2(0.001), vec2(0.999))).rgb;
    vec3 sceneB = texture(uSceneColor, clamp(screenUV+offB, vec2(0.001), vec2(0.999))).rgb;
    vec3 sceneColor = vec3(sceneR.r, sceneG.g, sceneB.b);

    // Transmitted colour: Beer absorption + refracted scene
    vec3 transmitted = sceneColor * beerTransmit;

    // --- Roughness blurs refraction (blend towards un-distorted for frosted glass) ---
    vec3 sceneFlat  = texture(uSceneColor, screenUV).rgb * beerTransmit;
    transmitted     = mix(transmitted, sceneFlat, uRoughness * uRoughness);

    // --- GGX Specular (outer surface) ---
    float alpha  = uRoughness * uRoughness;
    float alpha2 = max(alpha*alpha, 0.0001);
    vec3  Lo = vec3(0.0);

    // Directional light
    vec3  L   = normalize(-uDirLightDir);
    vec3  H   = normalize(V+L);
    float NdL = max(dot(N,L),0.0);
    float NdH = max(dot(N,H),0.0);
    float VdH = max(dot(V,H),0.0);
    float D   = D_GGX(NdH, alpha2);
    float Vis = V_SmithGGX(NdV, max(NdL,0.001), alpha2);
    float Fd  = F_Schlick(VdH, F0_scalar);
    vec3 dirSpec = D * Vis * Fd * uDirLightColor * uDirLightIntensity * NdL;
    // Soft diffuse for colour interaction with glass tint
    vec3 dirDiff = tint * uDirLightColor * uDirLightIntensity * NdL * 0.15 * (1.0-Fd);
    Lo += dirSpec + dirDiff;

    // Point lights
    for(int i=0;i<uNumPointLights;i++){
        vec3  lv   = uPointLights[i].pos - vFragPos;
        float dist = length(lv);
        if(dist > uPointLights[i].radius) continue;
        vec3  Lp   = lv/dist;
        float att  = 1.0/(dist*dist+0.5);
        float win  = pow(max(1.0-pow(dist/uPointLights[i].radius,4.0),0.0),2.0);
        float NdLp = max(dot(N,Lp),0.0);
        vec3  Hp   = normalize(V+Lp);
        float NdHp = max(dot(N,Hp),0.0);
        float VdHp = max(dot(V,Hp),0.0);
        float Dp   = D_GGX(NdHp,alpha2);
        float Vp   = V_SmithGGX(NdV,max(NdLp,0.001),alpha2);
        float Fp   = F_Schlick(VdHp,F0_scalar);
        vec3 col   = uPointLights[i].color*uPointLights[i].intensity*att*win;
        Lo += col*(Dp*Vp*Fp*NdLp + tint*NdLp*0.12*(1.0-Fp));
    }

    // --- Environment reflection (voxel-based) ---
    vec3 R = reflect(-V,N);
    vec3 envRefl = sampleEnv(R, uRoughness) * fresnel * 1.5;

    // --- Second internal surface specular (fake sub-surface bounce) ---
    // The back-face of glass also has a highlight, slightly offset
    vec3 N2 = -N;
    vec3 H2 = normalize(V + L);
    float NdH2 = max(dot(N2,H2),0.0);
    float innerSpec = D_GGX(NdH2, alpha2) * V_SmithGGX(NdV, max(dot(N2,L),0.001), alpha2)
                      * F_Schlick(dot(V,H2), F0_scalar*0.5)
                      * max(dot(N2,L),0.0) * uDirLightIntensity * 0.3;
    vec3 innerColor = innerSpec * uDirLightColor * tint;

    // --- Compose ---
    vec3 finalColor = transmitted*(1.0-fresnel*0.5) + Lo + envRefl + innerColor;

    FragColor = vec4(finalColor, finalAlpha);
})";

// ============================================================
//  Background System
//  Modes: 0=Solid, 1=Gradient, 2=Procedural Sky, 3=Studio,
//         4=Night Sky, 5=Sunset, 6=Checkerboard
// ============================================================
static const char* bgVS = R"(
#version 460 core
layout(location=0) in vec2 aPos;
layout(location=1) in vec2 aUV;
out vec2 vUV;
out vec3 vRayDir;
uniform mat4 uInvViewProj;
void main(){
    vUV = aUV;
    vec4 clip  = vec4(aPos, 0.0, 1.0);
    vec4 world = uInvViewProj * clip;
    vRayDir    = world.xyz / world.w;
    gl_Position = vec4(aPos, 0.9999, 1.0);
})";

static const char* bgFS = R"(
#version 460 core
in vec2 vUV;
in vec3 vRayDir;
out vec4 FragColor;

uniform int   uBgMode;
uniform vec3  uBgColorA;
uniform vec3  uBgColorB;
uniform vec3  uSunDir;
uniform float uSunIntensity;
uniform float uBgExposure;

const float PI = 3.14159265;

vec3 preethamSky(vec3 rayDir, vec3 sunDir){
    vec3 d  = normalize(rayDir);
    vec3 s  = normalize(sunDir);
    float cosT  = max(d.y, 0.001);
    float cosTh = dot(d, s);
    float rayleigh = 1.0 + cosTh*cosTh;
    float mie      = pow(max(cosTh, 0.0), 128.0) * 0.3;
    float horizon  = exp(-max(cosT, 0.0) * 4.0);
    vec3 sky = uBgColorA * rayleigh * (1.0 - horizon * 0.5);
    sky += vec3(1.0, 0.95, 0.7) * mie * uSunIntensity;
    sky  = mix(sky, uBgColorB, horizon * 0.6);
    return sky;
}
vec3 nightSky(vec3 rayDir){
    vec3 d = normalize(rayDir);
    vec3 col = uBgColorA * 0.02;
    float band = exp(-abs(dot(d, vec3(0.0,0.0,1.0))) * 3.0);
    col += vec3(0.1,0.08,0.12) * band * 0.3;
    float moon = pow(max(dot(d, normalize(-uSunDir)), 0.0), 1024.0);
    col += vec3(0.95,0.95,0.85) * moon * uSunIntensity * 0.5;
    return col;
}
vec3 sunsetSky(vec3 rayDir){
    vec3 d = normalize(rayDir);
    vec3 s = normalize(-uSunDir);
    float cosT  = d.y;
    float cosTh = dot(d, s);
    float horizon = exp(-abs(cosT) * 3.0);
    vec3 sky = mix(uBgColorA, uBgColorB, clamp(-cosT*0.5+0.5,0.0,1.0));
    sky += vec3(1.0,0.3,0.05) * pow(max(cosTh,0.0),16.0) * uSunIntensity * 0.8;
    sky += vec3(1.0,0.6,0.1) * horizon * 0.5;
    sky  = mix(sky, vec3(0.02,0.01,0.03), max(-cosT,0.0));
    return sky;
}
vec3 studioGrad(vec2 uv){
    float dist = length(uv - vec2(0.5));
    float vign = 1.0 - smoothstep(0.3, 1.0, dist);
    return mix(uBgColorB, uBgColorA, vign*vign);
}
vec3 checker(vec2 uv){
    vec2 g = floor(uv * 16.0);
    float c = mod(g.x + g.y, 2.0);
    return mix(uBgColorB, uBgColorA, c);
}

void main(){
    vec3 col = vec3(0.0);
    vec3 dir = normalize(vRayDir);
    float t  = dir.y * 0.5 + 0.5;
    if      (uBgMode == 0) col = uBgColorA;
    else if (uBgMode == 1) col = mix(uBgColorB, uBgColorA, t);
    else if (uBgMode == 2) col = preethamSky(dir, -uSunDir);
    else if (uBgMode == 3) col = studioGrad(vUV);
    else if (uBgMode == 4) col = nightSky(dir);
    else if (uBgMode == 5) col = sunsetSky(dir);
    else if (uBgMode == 6) col = checker(vUV);
    col *= uBgExposure;
    FragColor = vec4(col, 1.0);
})";

struct Renderer {
    int width = SCR_W, height = SCR_H;
    GBuffer      gbuffer;
    ShadowSystem shadow;
    VCTSystem    vct;
    PostFX       postfx;
    GLuint gProg = 0, shadowProg = 0, lightProg = 0, glassProg = 0, bgProg = 0;

    // Settings
    bool  enableVCT = false;
    bool  vctInitialized = false;  // lazy-init: VCT textures allocated on first enable
    float vctIndirect = 1.0f;
    float vctSpecular = 0.5f;
    float exposure = 1.0f;
    float gamma = 2.2f;
    int   voxelizeInterval = 60;
    int   frameCount = 0;

    // Glass settings
    float glassThickness = 0.05f;  // world-space thickness estimate
    float glassChromaticAb = 0.5f;   // chromatic aberration
    float glassIOR = 1.5f;   // index of refraction

    // Background settings
    int   bgMode = 2;                                  // default: procedural sky
    glm::vec3 bgColorA = glm::vec3(0.20f, 0.45f, 0.85f); // sky zenith / top
    glm::vec3 bgColorB = glm::vec3(0.65f, 0.75f, 0.55f); // horizon / bottom
    float bgExposure = 1.0f;

    // Dew BRDF v2 parameters (Callisto-inspired)
    float dewDiffFresnel = 1.0f;
    float dewDiffFresnelFalloff = 0.75f;
    float dewRetro = 1.0f;
    float dewRetroFalloff = 0.75f;
    float dewSmoothTerminator = 0.0f;
    float dewTerminatorLen = 0.5f;
    float dewSpecFresnelExp = 0.5f;
    float dewDualSpecRoughScale = 2.0f;
    float dewDualSpecOpacity = 0.0f;
    bool  wireframe = false;

    void init() {
        gbuffer.init(width, height);
        shadow.init();
        // VCT is deprecated/disabled by default — it costs ~40ms/frame at VOXEL_DIM=64
        // with no perceptible visual benefit over the analytical IBL fallback.
        // Re-enable by checking the "Enable VCT" box in the Renderer UI panel,
        // which will call vct.init() lazily on first enable (see drawScene).
        // vct.init() is NOT called here intentionally.
        postfx.init(width, height);
        gProg = linkProgram(gVS, gFS);
        shadowProg = linkProgram(shadowVS, shadowFS, shadowGS);
        // Concatenate the three lightFS pieces (split to stay under MSVC's 16 KB string literal limit)
        std::string lightFS_combined = std::string(lightFS_a) + lightFS_a2 + lightFS_b + lightFS_c;
        lightProg = linkProgram(lightVS, lightFS_combined.c_str());
        glassProg = linkProgram(glassVS, glassFS);
        bgProg = linkProgram(bgVS, bgFS);
        spdlog::info("Renderer initialized ({}x{})", width, height);
    }

    void geometryPass(entt::registry& /*reg*/) {
        // Geometry pass is fully handled inside drawScene()
    }

    void shadowPass(entt::registry& reg,
        const glm::mat4& view, const Camera& cam) {
        // Find directional light
        glm::vec3 lightDir = glm::normalize(glm::vec3(-0.5f, -1, -0.3f));
        glm::vec3 lightColor(1, 0.95f, 0.85f);
        float     lightInt = 3.0f;
        auto dv = reg.view<DirectionalLightComponent>();
        dv.each([&](DirectionalLightComponent& dl) {
            lightDir = dl.direction;
            lightColor = dl.color;
            lightInt = dl.intensity;
            });
        shadow.computeLightSpaceMats(lightDir, view,
            glm::radians(cam.fov), (float)width / height, 0.1f, 500.0f);

        glBindFramebuffer(GL_FRAMEBUFFER, shadow.fbo);
        glViewport(0, 0, SHADOW_RES, SHADOW_RES);
        glClear(GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glCullFace(GL_FRONT);
        // Depth clamp: prevents geometry outside the frustum near-plane from
        // clipping, which would leave holes in the shadow map for tall objects.
        glEnable(GL_DEPTH_CLAMP);
        // Polygon offset: pushes shadow map depths slightly away from the light
        // to reduce self-shadowing acne on back faces (complements the bias in shader).
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(2.0f, 4.0f);
        glUseProgram(shadowProg);
        for (int i = 0; i < CSM_CASCADES; i++) {
            std::string n = "uLightSpaceMats[" + std::to_string(i) + "]";
            setUniform(shadowProg, n.c_str(), shadow.lightSpaceMats[i]);
        }
        auto mv = reg.view<ModelComponent, TransformComponent>();
        mv.each([&](entt::entity e, ModelComponent& model, TransformComponent& tf) {
            glm::mat4 M = tf.matrix();
            for (auto& mesh : model.meshes) {
                setUniform(shadowProg, "uModel", M * mesh.localTransform);
                glBindVertexArray(mesh.vao);
                glDrawElements(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_INT, nullptr);
            }
            });
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDisable(GL_DEPTH_CLAMP);
        glCullFace(GL_BACK);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        // Voxelize periodically (only if VCT is enabled)
        if (enableVCT) {
            if (!vctInitialized) {
                spdlog::info("VCT enabled — initializing voxel textures (VOXEL_DIM={})", VOXEL_DIM);
                vct.init();
                vctInitialized = true;
            }
            if (frameCount % voxelizeInterval == 0) {
                std::vector<entt::entity> ents;
                mv.each([&](entt::entity e, ModelComponent&, TransformComponent&) { ents.push_back(e); });
                vct.voxelize(shadowProg, ents, reg);
                vct.injectRadiance(lightDir, lightColor, lightInt);
            }
        }
    }

    void drawScene(entt::registry& reg,
        const glm::mat4& view, const glm::mat4& proj) {
        glBindFramebuffer(GL_FRAMEBUFFER, postfx.hdrFBO);
        glViewport(0, 0, width, height);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        // ---- Geometry pass ----
        glBindFramebuffer(GL_FRAMEBUFFER, gbuffer.fbo);
        glViewport(0, 0, width, height);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_CULL_FACE);
        if (wireframe) glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        glUseProgram(gProg);
        setUniform(gProg, "uView", view);
        setUniform(gProg, "uProj", proj);
        auto mv = reg.view<ModelComponent, TransformComponent>();
        mv.each([&](entt::entity, ModelComponent& model, TransformComponent& tf) {
            glm::mat4 M = tf.matrix();
            for (auto& mesh : model.meshes) {
                // Skip glass materials in geometry pass - render in transparency pass
                if (mesh.mat.isGlass) continue;

                // Two-sided rendering for thin alpha-masked surfaces (hood, blades, cloth)
                // so back-faces aren't culled where the mesh is very thin.
                bool twoSided = mesh.mat.alphaCutout;
                if (twoSided) glDisable(GL_CULL_FACE);

                setUniform(gProg, "uModel", M * mesh.localTransform);
                setUniform(gProg, "uAlbedo", mesh.mat.albedo);
                setUniform(gProg, "uMetallic", mesh.mat.metallic);
                setUniform(gProg, "uRoughness", mesh.mat.roughness);
                setUniform(gProg, "uEmissive", mesh.mat.emissive);
                setUniform(gProg, "uAlpha", mesh.mat.alpha);
                setUniform(gProg, "uAlphaCutout", (int)mesh.mat.alphaCutout);
                auto bindTex = [&](GLuint t, int slot, const char* uni, const char* has) {
                    glActiveTexture(GL_TEXTURE0 + slot);
                    glBindTexture(GL_TEXTURE_2D, t ? t : 0);
                    setUniform(gProg, uni, slot);
                    setUniform(gProg, has, t ? 1 : 0);
                    };
                bindTex(mesh.mat.albedoMap, 0, "uAlbedoMap", "uHasAlbedo");
                bindTex(mesh.mat.normalMap, 1, "uNormalMap", "uHasNormal");
                bindTex(mesh.mat.metallicMap, 2, "uMetallicMap", "uHasMetallic");
                bindTex(mesh.mat.roughnessMap, 3, "uRoughnessMap", "uHasRoughness");
                bindTex(mesh.mat.aoMap, 4, "uAOMap", "uHasAO");
                bindTex(mesh.mat.emissiveMap, 5, "uEmissiveMap", "uHasEmissive");
                glBindVertexArray(mesh.vao);
                glDrawElements(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_INT, nullptr);
                if (twoSided) glEnable(GL_CULL_FACE);
            }
            });
        if (wireframe) glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

        // ---- Lighting pass ----
        glBindFramebuffer(GL_FRAMEBUFFER, postfx.hdrFBO);
        glViewport(0, 0, width, height);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glUseProgram(lightProg);

        // Bind GBuffer
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, gbuffer.gPosition);   setUniform(lightProg, "gPosition", 0);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, gbuffer.gNormal);     setUniform(lightProg, "gNormal", 1);
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, gbuffer.gAlbedoSpec); setUniform(lightProg, "gAlbedoSpec", 2);
        glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, gbuffer.gMRA);        setUniform(lightProg, "gMRA", 3);
        glActiveTexture(GL_TEXTURE4); glBindTexture(GL_TEXTURE_2D, gbuffer.gEmissive);   setUniform(lightProg, "gEmissive", 4);
        glActiveTexture(GL_TEXTURE5); glBindTexture(GL_TEXTURE_2D_ARRAY, shadow.shadowArray); setUniform(lightProg, "uShadowMap", 5);
        // Only bind VCT radiance texture if it has been initialised; otherwise bind 0
        // (the shader checks uEnableVCT before sampling, so a null bind is safe).
        glActiveTexture(GL_TEXTURE6);
        glBindTexture(GL_TEXTURE_3D, vctInitialized ? vct.voxelRadiance : 0);
        setUniform(lightProg, "uVoxelRadiance", 6);

        // CSM matrices + cascade texel sizes (used for bias scaling in shader)
        for (int i = 0; i < CSM_CASCADES; i++) {
            std::string n = "uLightSpaceMats[" + std::to_string(i) + "]";
            setUniform(lightProg, n.c_str(), shadow.lightSpaceMats[i]);
            std::string ce = "uCascadeEnds[" + std::to_string(i) + "]";
            setUniform(lightProg, ce.c_str(), shadow.cascadeEnds[i]);
            std::string ts = "uCascadeTexelSize[" + std::to_string(i) + "]";
            setUniform(lightProg, ts.c_str(), shadow.texelWorldSize[i]);
        }
        setUniform(lightProg, "uView", view);

        // Directional light
        glm::vec3 dirDir = glm::normalize(glm::vec3(-0.5f, -1, -0.3f));
        glm::vec3 dirCol(1, 0.95f, 0.85f); float dirInt = 3.0f;
        auto dv = reg.view<DirectionalLightComponent>();
        dv.each([&](DirectionalLightComponent& dl) { dirDir = dl.direction; dirCol = dl.color; dirInt = dl.intensity; });
        setUniform(lightProg, "uDirLightDir", dirDir);
        setUniform(lightProg, "uDirLightColor", dirCol);
        setUniform(lightProg, "uDirLightIntensity", dirInt);

        // Point lights
        auto pv = reg.view<PointLightComponent, TransformComponent>();
        int plIdx = 0;
        pv.each([&](PointLightComponent& pl, TransformComponent& tf) {
            if (plIdx >= 16) return;
            std::string b = "uPointLights[" + std::to_string(plIdx) + "]";
            setUniform(lightProg, (b + ".pos").c_str(), tf.position);
            setUniform(lightProg, (b + ".color").c_str(), pl.color);
            setUniform(lightProg, (b + ".intensity").c_str(), pl.intensity);
            setUniform(lightProg, (b + ".radius").c_str(), pl.radius);
            plIdx++;
            });
        setUniform(lightProg, "uNumPointLights", plIdx);

        // Camera
        // Reconstruct pos from view
        glm::mat4 invV = glm::inverse(view);
        glm::vec3 camPos = glm::vec3(invV[3]);
        setUniform(lightProg, "uCamPos", camPos);

        // VCT
        setUniform(lightProg, "uVoxelWorldSize", vct.worldSize);
        setUniform(lightProg, "uVoxelDim", vct.dim);
        setUniform(lightProg, "uVCTIndirectStrength", vctIndirect);
        setUniform(lightProg, "uVCTSpecularStrength", vctSpecular);
        setUniform(lightProg, "uEnableVCT", (int)enableVCT);

        // Dew BRDF v2 parameters
        setUniform(lightProg, "uDewDiffFresnel", dewDiffFresnel);
        setUniform(lightProg, "uDewDiffFresnelFalloff", dewDiffFresnelFalloff);
        setUniform(lightProg, "uDewRetro", dewRetro);
        setUniform(lightProg, "uDewRetroFalloff", dewRetroFalloff);
        setUniform(lightProg, "uDewSmoothTerminator", dewSmoothTerminator);
        setUniform(lightProg, "uDewTerminatorLen", dewTerminatorLen);
        setUniform(lightProg, "uDewSpecFresnelExp", dewSpecFresnelExp);
        setUniform(lightProg, "uDewDualSpecRoughScale", dewDualSpecRoughScale);
        setUniform(lightProg, "uDewDualSpecOpacity", dewDualSpecOpacity);
        renderQuad();

        // ---- Background pass (drawn into HDR FBO behind geometry) ----
        // First blit the geometry depth from GBuffer into HDR FBO so the
        // background quad (at gl_Position.z = 0.9999) is occluded by geometry.
        glBindFramebuffer(GL_READ_FRAMEBUFFER, gbuffer.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, postfx.hdrFBO);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
            GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, postfx.hdrFBO);
        glViewport(0, 0, width, height);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);   // draw where depth == far (0.9999 after projection)
        glDepthMask(GL_FALSE);    // don't overwrite depth with background
        glUseProgram(bgProg);
        glm::mat4 invVP = glm::inverse(proj * view);
        setUniform(bgProg, "uInvViewProj", invVP);
        setUniform(bgProg, "uBgMode", bgMode);
        setUniform(bgProg, "uBgColorA", bgColorA);
        setUniform(bgProg, "uBgColorB", bgColorB);
        setUniform(bgProg, "uBgExposure", bgExposure);
        setUniform(bgProg, "uSunIntensity", dirInt);
        setUniform(bgProg, "uSunDir", dirDir);
        renderQuad();
        glDepthFunc(GL_LESS);
        glDepthMask(GL_TRUE);

        // ---- Glass / Transparency pass (forward, blended on top of HDR buffer) ----
        // Depth already blitted from GBuffer above — glass respects scene geometry depth.
        glBindFramebuffer(GL_FRAMEBUFFER, postfx.hdrFBO);
        glViewport(0, 0, width, height);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDisable(GL_CULL_FACE);

        glUseProgram(glassProg);
        setUniform(glassProg, "uView", view);
        setUniform(glassProg, "uProj", proj);
        setUniform(glassProg, "uCamPos", camPos);
        setUniform(glassProg, "uScreenSize", glm::vec2((float)width, (float)height));
        // Directional light for glass specular
        setUniform(glassProg, "uDirLightDir", dirDir);
        setUniform(glassProg, "uDirLightColor", dirCol);
        setUniform(glassProg, "uDirLightIntensity", dirInt);
        // Pass point lights to glass shader
        int glassPlIdx = 0;
        pv.each([&](PointLightComponent& pl, TransformComponent& tf) {
            if (glassPlIdx >= 16) return;
            std::string b = "uPointLights[" + std::to_string(glassPlIdx) + "]";
            setUniform(glassProg, (b + ".pos").c_str(), tf.position);
            setUniform(glassProg, (b + ".color").c_str(), pl.color);
            setUniform(glassProg, (b + ".intensity").c_str(), pl.intensity);
            setUniform(glassProg, (b + ".radius").c_str(), pl.radius);
            glassPlIdx++;
            });
        setUniform(glassProg, "uNumPointLights", glassPlIdx);
        // New glass quality params
        setUniform(glassProg, "uGlassThickness", glassThickness);
        setUniform(glassProg, "uChromaticAberr", glassChromaticAb);
        setUniform(glassProg, "uIOR", glassIOR);
        // Scene color for refraction
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, postfx.hdrColor[0]);
        setUniform(glassProg, "uSceneColor", 0);
        // Voxel env for reflections (only if VCT has been initialised)
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_3D, vctInitialized ? vct.voxelRadiance : 0);
        setUniform(glassProg, "uVoxelRadiance", 2);
        setUniform(glassProg, "uVoxelWorldSize", vct.worldSize);
        setUniform(glassProg, "uVoxelDim", vct.dim);

        mv.each([&](entt::entity, ModelComponent& model, TransformComponent& tf) {
            glm::mat4 M = tf.matrix();
            for (auto& mesh : model.meshes) {
                if (!mesh.mat.isGlass) continue;
                setUniform(glassProg, "uModel", M * mesh.localTransform);
                setUniform(glassProg, "uAlbedo", mesh.mat.albedo);
                setUniform(glassProg, "uAlpha", mesh.mat.alpha);
                setUniform(glassProg, "uRoughness", mesh.mat.roughness);
                glActiveTexture(GL_TEXTURE1);
                if (mesh.mat.albedoMap) {
                    glBindTexture(GL_TEXTURE_2D, mesh.mat.albedoMap);
                    setUniform(glassProg, "uHasAlbedo", 1);
                }
                else {
                    glBindTexture(GL_TEXTURE_2D, 0);
                    setUniform(glassProg, "uHasAlbedo", 0);
                }
                setUniform(glassProg, "uAlbedoMap", 1);
                glBindVertexArray(mesh.vao);
                glDrawElements(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_INT, nullptr);
            }
            });

        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        glEnable(GL_CULL_FACE);

        // ---- Bloom + Tonemap ----
        postfx.renderBloom(width, height);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, width, height);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glUseProgram(postfx.hdrProg);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, postfx.hdrColor[0]); setUniform(postfx.hdrProg, "uHDR", 0);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, postfx.pingpongColor[0]); setUniform(postfx.hdrProg, "uBloom", 1);
        setUniform(postfx.hdrProg, "uExposure", exposure);
        setUniform(postfx.hdrProg, "uGamma", gamma);
        renderQuad();
        glEnable(GL_DEPTH_TEST);

        frameCount++;
    }
};

// ============================================================
//  Global state
// ============================================================
static Camera    g_cam;
static bool      g_mouseCapture = false;
static float     g_lastFrame = 0;
static entt::registry g_reg;
static Renderer  g_renderer;

// ============================================================
//  GLFW callbacks
// ============================================================
static void framebufferSizeCB(GLFWwindow*, int w, int h) {
    if (w <= 0 || h <= 0) return; // ignore minimize events
    g_renderer.width = w;
    g_renderer.height = h;
    glViewport(0, 0, w, h);
    // Rebuild all size-dependent FBOs at the new resolution.
    // GBuffer and PostFX textures were allocated at startup size and must
    // be recreated on every resize/fullscreen toggle — otherwise deferred
    // rendering still happens at the old (smaller) resolution.
    g_renderer.gbuffer.resize(w, h);
    g_renderer.postfx.resize(w, h);
}
static void mouseButtonCB(GLFWwindow* win, int btn, int action, int) {
    if (ImGui::GetIO().WantCaptureMouse) return;
    // Right-click TOGGLES mouse capture so WASD works without holding the button
    if (btn == GLFW_MOUSE_BUTTON_RIGHT && action == GLFW_PRESS) {
        g_mouseCapture = !g_mouseCapture;
        glfwSetInputMode(win, GLFW_CURSOR,
            g_mouseCapture ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
        g_cam.firstMouse = true; // always reset to prevent camera jump
    }
    // Middle mouse button also toggles capture
    if (btn == GLFW_MOUSE_BUTTON_MIDDLE && action == GLFW_PRESS) {
        g_mouseCapture = !g_mouseCapture;
        glfwSetInputMode(win, GLFW_CURSOR,
            g_mouseCapture ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
        g_cam.firstMouse = true;
    }
}
static void cursorPosCB(GLFWwindow*, double x, double y) {
    if (g_mouseCapture) g_cam.processMouse(x, y);
}
static void scrollCB(GLFWwindow*, double, double dy) {
    if (!ImGui::GetIO().WantCaptureMouse)
        g_cam.fov = glm::clamp(g_cam.fov - (float)dy * 2.0f, 10.0f, 90.0f);
}

// ============================================================
//  Spawn helpers
// ============================================================
static entt::entity spawnModel(const std::string& path,
    glm::vec3 pos = { 0,0,0 }) {
    ModelComponent mc;
    if (!loadModel(path, mc)) return entt::tombstone;
    auto e = g_reg.create();
    g_reg.emplace<ModelComponent>(e, std::move(mc));
    auto& tf = g_reg.emplace<TransformComponent>(e);
    tf.position = pos;
    return e;
}
static entt::entity spawnPointLight(glm::vec3 pos = { 0,2,0 },
    glm::vec3 col = { 1,1,1 },
    float intensity = 10.0f,
    float radius = 10.0f) {
    auto e = g_reg.create();
    auto& tf = g_reg.emplace<TransformComponent>(e);
    tf.position = pos;
    auto& pl = g_reg.emplace<PointLightComponent>(e);
    pl.color = col;
    pl.intensity = intensity;
    pl.radius = radius;
    return e;
}

// ============================================================
//  ImGui Panel
// ============================================================
static std::vector<entt::entity> g_models;
static std::vector<entt::entity> g_pointLights;
static entt::entity              g_dirLight = entt::tombstone;

static void drawImGui() {
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();

    // ---- Main Menu ----
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("Import Model...")) {
                std::string path = platformOpenDialog();
                if (!path.empty()) {
                    entt::entity e = spawnModel(path);
                    if (e != entt::tombstone) g_models.push_back(e);
                }
            }
            if (ImGui::MenuItem("Exit")) { exit(0); }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Add")) {
            if (ImGui::MenuItem("Point Light")) {
                g_pointLights.push_back(spawnPointLight({ 0,2,0 }));
            }
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }

    // ---- Scene Hierarchy ----
    ImGui::SetNextWindowPos({ 0,20 }, ImGuiCond_Once);
    ImGui::SetNextWindowSize({ 300,400 }, ImGuiCond_Once);
    ImGui::Begin("Scene");
    ImGui::Text("Models (%zu)", g_models.size());
    ImGui::Separator();
    static int selectedModel = -1;
    for (int i = 0; i < (int)g_models.size(); i++) {
        auto e = g_models[i];
        auto& mc = g_reg.get<ModelComponent>(e);
        bool sel = selectedModel == i;
        if (ImGui::Selectable(mc.name.c_str(), sel))
            selectedModel = i;
    }
    ImGui::Spacing();
    ImGui::Text("Point Lights (%zu)", g_pointLights.size());
    ImGui::Separator();
    static int selectedPL = -1;
    for (int i = 0; i < (int)g_pointLights.size(); i++) {
        std::string lbl = "PointLight " + std::to_string(i);
        bool sel = selectedPL == i;
        if (ImGui::Selectable(lbl.c_str(), sel)) selectedPL = i;
    }
    ImGui::End();

    // ---- Inspector ----
    ImGui::SetNextWindowPos({ 0,420 }, ImGuiCond_Once);
    ImGui::SetNextWindowSize({ 300,300 }, ImGuiCond_Once);
    ImGui::Begin("Inspector");
    if (selectedModel >= 0 && selectedModel < (int)g_models.size()) {
        auto e = g_models[selectedModel];
        auto& tf = g_reg.get<TransformComponent>(e);
        auto& mc = g_reg.get<ModelComponent>(e);
        ImGui::Text("Model: %s", mc.name.c_str());
        ImGui::DragFloat3("Position##m", glm::value_ptr(tf.position), 0.1f);
        ImGui::DragFloat3("Rotation##m", glm::value_ptr(tf.rotation), 1.0f);
        ImGui::DragFloat3("Scale##m", glm::value_ptr(tf.scale), 0.01f);
        if (ImGui::Button("Delete##m")) {
            g_reg.destroy(e);
            g_models.erase(g_models.begin() + selectedModel);
            selectedModel = -1;
        }
    }
    if (selectedPL >= 0 && selectedPL < (int)g_pointLights.size()) {
        auto e = g_pointLights[selectedPL];
        auto& tf = g_reg.get<TransformComponent>(e);
        auto& pl = g_reg.get<PointLightComponent>(e);
        ImGui::Text("Point Light %d", selectedPL);
        ImGui::DragFloat3("Position##pl", glm::value_ptr(tf.position), 0.1f);
        ImGui::ColorEdit3("Color##pl", glm::value_ptr(pl.color));
        ImGui::DragFloat("Intensity##pl", &pl.intensity, 0.1f, 0, 100);
        ImGui::DragFloat("Radius##pl", &pl.radius, 0.1f, 0, 100);
        if (ImGui::Button("Delete##pl")) {
            g_reg.destroy(e);
            g_pointLights.erase(g_pointLights.begin() + selectedPL);
            selectedPL = -1;
        }
    }
    ImGui::End();

    // ---- Renderer Settings ----
    ImGui::SetNextWindowPos({ SCR_W - 320,20 }, ImGuiCond_Once);
    ImGui::SetNextWindowSize({ 300, 500 }, ImGuiCond_Once);
    ImGui::Begin("Renderer");
    ImGui::SeparatorText("Tone Mapping");
    ImGui::DragFloat("Exposure", &g_renderer.exposure, 0.05f, 0.1f, 10.0f);
    ImGui::DragFloat("Gamma", &g_renderer.gamma, 0.05f, 1.0f, 3.0f);
    ImGui::SeparatorText("VCT GI (Experimental - High Cost)");
    ImGui::TextColored(ImVec4(1, 0.6f, 0.1f, 1), "WARNING: Enabling VCT costs ~40ms/frame.");
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1), "Analytical IBL is used when disabled.");
    ImGui::Checkbox("Enable VCT", &g_renderer.enableVCT);
    ImGui::DragFloat("Indirect Str", &g_renderer.vctIndirect, 0.05f, 0, 5);
    ImGui::DragFloat("Specular Str", &g_renderer.vctSpecular, 0.05f, 0, 5);
    ImGui::DragInt("Revox Interval", &g_renderer.voxelizeInterval, 1, 1, 120);
    ImGui::Text("Voxel Dim: %d^3", VOXEL_DIM);
    ImGui::Text("Voxel World Size: %.1f", VOXEL_WORLD_SZ);
    ImGui::SeparatorText("Shadows (CSM)");
    if (g_dirLight != entt::tombstone) {
        auto& dl = g_reg.get<DirectionalLightComponent>(g_dirLight);
        ImGui::DragFloat3("Dir", glm::value_ptr(dl.direction), 0.01f, -1, 1);
        dl.direction = glm::normalize(dl.direction);
        ImGui::ColorEdit3("Sun Color", glm::value_ptr(dl.color));
        ImGui::DragFloat("Sun Int", &dl.intensity, 0.1f, 0, 20);
    }
    ImGui::SeparatorText("Misc");
    ImGui::Checkbox("Wireframe", &g_renderer.wireframe);
    ImGui::SeparatorText("Background");
    {
        static const char* bgNames[] = {
            "Solid Color","Gradient","Procedural Sky",
            "Studio","Night Sky","Sunset","Checkerboard"
        };
        ImGui::Combo("Mode##bg", &g_renderer.bgMode, bgNames, 7);
        ImGui::ColorEdit3("Color A##bg", glm::value_ptr(g_renderer.bgColorA));
        ImGui::ColorEdit3("Color B##bg", glm::value_ptr(g_renderer.bgColorB));
        ImGui::DragFloat("Bg Exposure##bg", &g_renderer.bgExposure, 0.05f, 0.1f, 5.0f);
    }
    ImGui::SeparatorText("Glass");
    ImGui::DragFloat("IOR##glass", &g_renderer.glassIOR, 0.01f, 1.0f, 3.0f);
    ImGui::DragFloat("Thickness##glass", &g_renderer.glassThickness, 0.005f, 0.001f, 1.0f);
    ImGui::DragFloat("Chromatic Ab##gl", &g_renderer.glassChromaticAb, 0.05f, 0.0f, 2.0f);
    ImGui::SeparatorText("Dew BRDF v2");
    ImGui::DragFloat("Diff Fresnel", &g_renderer.dewDiffFresnel, 0.05f, 0.0f, 4.0f);
    ImGui::DragFloat("Diff Fres Falloff", &g_renderer.dewDiffFresnelFalloff, 0.01f, 0.0f, 1.0f);
    ImGui::DragFloat("Retroreflection", &g_renderer.dewRetro, 0.05f, 0.0f, 4.0f);
    ImGui::DragFloat("Retro Falloff", &g_renderer.dewRetroFalloff, 0.01f, 0.0f, 1.0f);
    ImGui::DragFloat("Smooth Terminator", &g_renderer.dewSmoothTerminator, 0.01f, -1.0f, 1.0f);
    ImGui::DragFloat("Terminator Len", &g_renderer.dewTerminatorLen, 0.01f, 0.0f, 1.0f);
    ImGui::DragFloat("Spec Fresnel Exp", &g_renderer.dewSpecFresnelExp, 0.01f, 0.0f, 1.0f);
    ImGui::DragFloat("Dual Spec Scale", &g_renderer.dewDualSpecRoughScale, 0.1f, 1.0f, 16.0f);
    ImGui::DragFloat("Dual Spec Opacity", &g_renderer.dewDualSpecOpacity, 0.01f, 0.0f, 1.0f);
    ImGui::SeparatorText("Camera");
    ImGui::DragFloat3("Cam Pos", glm::value_ptr(g_cam.pos), 0.1f);
    ImGui::DragFloat("Cam Speed", &g_cam.speed, 0.1f, 0.1f, 50.0f);
    ImGui::DragFloat("Cam FOV", &g_cam.fov, 1.0f, 10.0f, 120.0f);
    ImGui::End();

    // ---- Stats ----
    ImGui::SetNextWindowPos({ SCR_W - 320, 540 }, ImGuiCond_Once);
    ImGui::SetNextWindowSize({ 300,100 }, ImGuiCond_Once);
    ImGui::Begin("Stats");
    ImGui::Text("FPS: %.1f", ImGui::GetIO().Framerate);
    ImGui::Text("Frame: %d", g_renderer.frameCount);
    int meshCount = 0;
    for (auto e : g_models) meshCount += (int)g_reg.get<ModelComponent>(e).meshes.size();
    ImGui::Text("Draw calls (geo): %d", meshCount);
    ImGui::End();

    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}

// ============================================================
//  Main
// ============================================================
int main() {
    spdlog::set_level(spdlog::level::info);
    spdlog::info("Starting Deferred VCT Renderer");

    // --- GLFW init ---
    if (!glfwInit()) { spdlog::critical("GLFW init failed"); return 1; }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 6);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_SAMPLES, 4);

    GLFWwindow* window = glfwCreateWindow(SCR_W, SCR_H,
        "Deferred VCT Renderer", nullptr, nullptr);
    if (!window) { spdlog::critical("Window creation failed"); glfwTerminate(); return 1; }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1); // vsync on to prevent tearing

    if (!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress)) {
        spdlog::critical("GLAD init failed"); return 1;
    }
    spdlog::info("OpenGL {}", (const char*)glGetString(GL_VERSION));

    glfwSetFramebufferSizeCallback(window, framebufferSizeCB);
    glfwSetMouseButtonCallback(window, mouseButtonCB);
    glfwSetCursorPosCallback(window, cursorPosCB);
    glfwSetScrollCallback(window, scrollCB);

    // --- ImGui ---
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO(); (void)io;
    // NOTE: NavEnableKeyboard removed — it hijacks WASD camera movement
    ImGui::StyleColorsDark();
    // Nicer style tweaks
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.FramePadding = { 6,4 };
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.08f, 0.10f, 0.95f);
    style.Colors[ImGuiCol_Header] = ImVec4(0.2f, 0.4f, 0.7f, 0.6f);
    style.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.3f, 0.5f, 0.9f, 0.8f);
    style.Colors[ImGuiCol_Button] = ImVec4(0.2f, 0.4f, 0.7f, 0.7f);
    style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.3f, 0.5f, 0.9f, 1.0f);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 460");

    // --- File dialog (platform native) ---
    dialogInit();

    // --- Renderer ---
    g_renderer.init();

    // --- Directional light entity ---
    g_dirLight = g_reg.create();
    auto& dl = g_reg.emplace<DirectionalLightComponent>(g_dirLight);
    dl.direction = glm::normalize(glm::vec3(-0.5f, -1, -0.3f));
    g_reg.emplace<TransformComponent>(g_dirLight);

    // --- Default scene: add some point lights ---
    g_pointLights.push_back(spawnPointLight({ 3,3,3 }, { 1,0.5f,0.2f }, 20, 15));
    g_pointLights.push_back(spawnPointLight({ -4,2,-2 }, { 0.2f,0.5f,1 }, 15, 12));

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);

    // ---- Main loop ----
    while (!glfwWindowShouldClose(window)) {
        float now = (float)glfwGetTime();
        float dt = now - g_lastFrame;
        g_lastFrame = now;

        glfwPollEvents();

        // WASD camera movement works always (unless typing in UI)
        if (!ImGui::GetIO().WantCaptureKeyboard)
            g_cam.processKeyboard(window, dt);

        // ESC to release mouse capture
        if (g_mouseCapture && glfwGetKey(window, GLFW_KEY_ESCAPE) == GLFW_PRESS) {
            g_mouseCapture = false;
            glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
            g_cam.firstMouse = true;
        }

        glm::mat4 view = g_cam.getView();
        glm::mat4 proj = g_cam.getProj((float)g_renderer.width / std::max(g_renderer.height, 1));

        // Shadow pass
        g_renderer.shadowPass(g_reg, view, g_cam);
        // Draw (geo + lighting + postfx)
        g_renderer.drawScene(g_reg, view, proj);
        // UI
        drawImGui();

        glfwSwapBuffers(window);
    }

    // Cleanup
    dialogQuit();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}