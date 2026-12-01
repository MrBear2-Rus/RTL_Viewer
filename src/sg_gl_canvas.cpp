// sg_gl_canvas.cpp — performance U9.2, the wxGL backend prototype.  See the header for its
// status: compiled only with -DSIGFLOW_RTL_VIEWER_WXGL=ON, never selected by default.
//
// Two Windows facts shape this file, and both are the reason it cannot simply call the
// GL entry points it uses:
//
//   * opengl32.dll exports OpenGL 1.1 only.  Every 1.5+/2.0 entry point (buffers, shaders)
//     must be resolved through wglGetProcAddress after a context is current, so they are
//     loaded into one small table instead of being linked;
//   * a driver may refuse any of them.  Everything that can fail - context creation,
//     version, buffer objects, shader compile and link - is checked and reported, so the
//     caller can keep the wxGraphicsContext path instead of showing a white window.
//
// The shader is a GLSL 110 compatibility profile with the projection as a uniform, because
// the point of a prototype is to run on the drivers the owners actually have.
#include "sg_gl_canvas.h"

#include <chrono>
#include <cstring>
#include <sstream>

namespace sgviewer::gl {
namespace {

using sigflow::graph_edit::perf::DrawBatch;
using sigflow::graph_edit::perf::DrawItem;
using sigflow::graph_edit::perf::DrawKind;

// wglGetProcAddress is not declared by GL/gl.h; declaring it here keeps the prototype from
// depending on the Windows SDK's wglext header.
extern "C" __declspec(dllimport) void* __stdcall wglGetProcAddress(const char* name);

// One row per entry point the prototype needs.  A missing one turns the backend off
// instead of crashing on the first call.
#define SG_GL_FUNCTION_LIST(X)                 \
    X(PFNGLCREATESHADERPROC, glCreateShader)   \
    X(PFNGLSHADERSOURCEPROC, glShaderSource)   \
    X(PFNGLCOMPILESHADERPROC, glCompileShader) \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv)     \
    X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram) \
    X(PFNGLATTACHSHADERPROC, glAttachShader)   \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram)     \
    X(PFNGLDETACHSHADERPROC, glDetachShader)   \
    X(PFNGLDELETESHADERPROC, glDeleteShader)   \
    X(PFNGLGETPROGRAMIVPROC, glGetProgramiv)   \
    X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog) \
    X(PFNGLDELETEPROGRAMPROC, glDeleteProgram) \
    X(PFNGLUSEPROGRAMPROC, glUseProgram)       \
    X(PFNGLGETATTRIBLOCATIONPROC, glGetAttribLocation) \
    X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) \
    X(PFNGLUNIFORM4FPROC, glUniform4f)         \
    X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) \
    X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, glDisableVertexAttribArray) \
    X(PFNGLGENBUFFERSPROC, glGenBuffers)       \
    X(PFNGLBINDBUFFERPROC, glBindBuffer)       \
    X(PFNGLBUFFERDATAPROC, glBufferData)       \
    X(PFNGLDELETEBUFFERSPROC, glDeleteBuffers) \
    X(PFNGLUNIFORM1IPROC, glUniform1i)         \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture)

struct GlApi {
#define SG_GL_DECLARE(type, name) type name = nullptr;
    SG_GL_FUNCTION_LIST(SG_GL_DECLARE)
#undef SG_GL_DECLARE
    bool loaded = false;
    std::string missing;
};

GlApi& Api() {
    static GlApi api;
    if (!api.loaded && api.missing.empty()) {
        std::string missing;
#define SG_GL_RESOLVE(type, name)                                              \
    api.name = reinterpret_cast<type>(wglGetProcAddress(#name));               \
    if (api.name == nullptr) missing += (missing.empty() ? "" : ", ") + std::string(#name);
        SG_GL_FUNCTION_LIST(SG_GL_RESOLVE)
#undef SG_GL_RESOLVE
        api.missing = missing;
        api.loaded = missing.empty();
    }
    return api;
}

const char* const kVertexShader = R"(#version 110
uniform vec4 u_viewport;
attribute vec2 a_position;
attribute vec4 a_colour;
varying vec4 v_colour;
void main() {
    // Screen pixels in, clip space out: the caller already applied the world transform, so
    // this projection is the only transform left.
    vec2 ndc = vec2((a_position.x / u_viewport.x) * 2.0 - 1.0,
                    1.0 - (a_position.y / u_viewport.y) * 2.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_colour = a_colour;
}
)";

const char* const kFragmentShader = R"(#version 110
varying vec4 v_colour;
void main() { gl_FragColor = v_colour; }
)";

// Text: the atlas stores coverage only (white glyph on black), so the fragment colour is the
// vertex tint times the sampled coverage.  One atlas entry therefore serves every colour the
// canvas uses, which is why labels do not multiply the texture.
const char* const kTextVertexShader = R"(#version 110
uniform vec4 u_viewport;
attribute vec2 a_position;
attribute vec2 a_uv;
attribute vec4 a_colour;
varying vec2 v_uv;
varying vec4 v_colour;
void main() {
    vec2 ndc = vec2((a_position.x / u_viewport.x) * 2.0 - 1.0,
                    1.0 - (a_position.y / u_viewport.y) * 2.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_uv = a_uv;
    v_colour = a_colour;
}
)";

const char* const kTextFragmentShader = R"(#version 110
uniform sampler2D u_atlas;
varying vec2 v_uv;
varying vec4 v_colour;
void main() {
    float coverage = texture2D(u_atlas, v_uv).r;
    gl_FragColor = vec4(v_colour.rgb, v_colour.a * coverage);
}
)";

GLuint CompileShader(GLenum type, const char* source, std::string* error) {
    GlApi& api = Api();
    const GLuint shader = api.glCreateShader(type);
    if (shader == 0) {
        if (error) *error = "glCreateShader returned 0";
        return 0;
    }
    api.glShaderSource(shader, 1, &source, nullptr);
    api.glCompileShader(shader);
    GLint compiled = 0;
    api.glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        GLint length = 0;
        api.glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
        std::string log(static_cast<std::size_t>(length > 1 ? length : 1), '\0');
        api.glGetShaderInfoLog(shader, length, nullptr, log.data());
        if (error) *error = std::string("shader compile failed: ") + log;
        api.glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint LinkProgram(const char* vertex_source, const char* fragment_source,
                   std::string* error) {
    GlApi& api = Api();
    const GLuint vertex = CompileShader(GL_VERTEX_SHADER, vertex_source, error);
    if (vertex == 0) return 0;
    const GLuint fragment = CompileShader(GL_FRAGMENT_SHADER, fragment_source, error);
    if (fragment == 0) {
        api.glDeleteShader(vertex);
        return 0;
    }
    const GLuint program = api.glCreateProgram();
    api.glAttachShader(program, vertex);
    api.glAttachShader(program, fragment);
    api.glLinkProgram(program);
    // The shader objects are no longer needed once linked.
    api.glDetachShader(program, vertex);
    api.glDetachShader(program, fragment);
    api.glDeleteShader(vertex);
    api.glDeleteShader(fragment);
    GLint linked = 0;
    api.glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        GLint length = 0;
        api.glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
        std::string log(static_cast<std::size_t>(length > 1 ? length : 1), '\0');
        api.glGetProgramInfoLog(program, length, nullptr, log.data());
        if (error) *error = std::string("program link failed: ") + log;
        api.glDeleteProgram(program);
        return 0;
    }
    return program;
}

std::string GlString(GLenum name) {
    const GLubyte* text = glGetString(name);
    return text == nullptr ? std::string() : std::string(reinterpret_cast<const char*>(text));
}

}  // namespace

Capability ProbeCapability() {
    Capability report;
    const std::string version = GlString(GL_VERSION);
    report.version = version;
    report.renderer = GlString(GL_RENDERER);
    report.vendor = GlString(GL_VENDOR);
    if (version.empty()) {
        report.reason = "no GL context is current, so the driver could not be queried";
        return report;
    }
    if (const char* space = std::strchr(version.c_str(), ' '); space != nullptr) {
        const std::string head = version.substr(0, static_cast<std::size_t>(space - version.c_str()));
        std::istringstream stream(head);
        char dot = 0;
        stream >> report.major >> dot >> report.minor;
    }
    GLint max_texture = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture);
    report.max_texture = static_cast<int>(max_texture);
    const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const std::string extension_text = extensions == nullptr ? std::string() : extensions;
    report.vertex_buffer_objects =
        (report.major > 1 || (report.major == 1 && report.minor >= 5)) ||
        extension_text.find("GL_ARB_vertex_buffer_object") != std::string::npos;
    if (!report.vertex_buffer_objects) {
        report.reason = "the driver reports no vertex buffer object support";
        return report;
    }
    if (report.major < 2) {
        report.reason = "GLSL requires at least OpenGL 2.0; this context reports " + version;
        return report;
    }
    const GlApi& api = Api();
    if (!api.loaded) {
        report.reason = "the GL entry points could not be resolved: " + api.missing;
        return report;
    }
    report.ok = true;
    report.reason = "OpenGL " + std::to_string(report.major) + "." +
                    std::to_string(report.minor) + " with vertex buffer objects";
    return report;
}

std::string DescribeAttributes() {
    return "prototype attributes: colour buffer, double buffer, depth 0, no multisample "
           "(a 2.1-compatible context so an older driver can still run the comparison)";
}

PackedScene Pack(const DrawBatch& batch, std::uint64_t revision) {
    PackedScene scene;
    scene.revision = revision;
    scene.triangles.reserve(batch.Size() * 6);
    scene.lines.reserve(batch.Size() * 2);
    const auto unpack = [](std::uint32_t rgba, Vertex* vertex) {
        vertex->r = static_cast<std::uint8_t>((rgba >> 24) & 0xff);
        vertex->g = static_cast<std::uint8_t>((rgba >> 16) & 0xff);
        vertex->b = static_cast<std::uint8_t>((rgba >> 8) & 0xff);
        vertex->a = static_cast<std::uint8_t>(rgba & 0xff);
    };
    for (const DrawItem& item : batch.Items()) {
        switch (item.kind) {
        case DrawKind::line: {
            Vertex a;
            a.x = static_cast<float>(item.x0);
            a.y = static_cast<float>(item.y0);
            unpack(item.rgba, &a);
            Vertex b;
            b.x = static_cast<float>(item.x1);
            b.y = static_cast<float>(item.y1);
            unpack(item.rgba, &b);
            scene.lines.push_back(a);
            scene.lines.push_back(b);
            ++scene.line_segments;
            break;
        }
        case DrawKind::quad:
        case DrawKind::ellipse: {
            // Both become one axis-aligned quad: the prototype compares batch throughput,
            // and a rounded corner or an ellipse is a tessellation detail that would change
            // the vertex count without changing the comparison.
            const float x0 = static_cast<float>(item.x);
            const float y0 = static_cast<float>(item.y);
            const float x1 = static_cast<float>(item.x + item.w);
            const float y1 = static_cast<float>(item.y + item.h);
            Vertex encode[6] = {{x0, y0, 0, 0, 0, 255}, {x1, y0, 0, 0, 0, 255},
                                {x1, y1, 0, 0, 0, 255}, {x0, y0, 0, 0, 0, 255},
                                {x1, y1, 0, 0, 0, 255}, {x0, y1, 0, 0, 0, 255}};
            for (Vertex& vertex : encode) unpack(item.rgba, &vertex);
            for (const Vertex& vertex : encode) scene.triangles.push_back(vertex);
            if (item.kind == DrawKind::ellipse) ++scene.ellipses;
            else ++scene.quads;
            break;
        }
        }
    }
    return scene;
}

}  // namespace sgviewer::gl

namespace {
// The attributes are deliberately the conservative set a 2.1 driver can satisfy: colour,
// double buffering, no depth (the graph is 2D and z-order is a draw-order decision).
wxGLAttributes RequestedAttributes() {
    wxGLAttributes attributes;
    attributes.PlatformDefaults().RGBA().DoubleBuffer().Depth(0).EndList();
    return attributes;
}
}  // namespace

SgGlCanvas::SgGlCanvas(wxWindow* parent) : wxGLCanvas(parent, RequestedAttributes()) {
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Bind(wxEVT_PAINT, &SgGlCanvas::OnPaint, this);
    Bind(wxEVT_SIZE, &SgGlCanvas::OnSize, this);
}

SgGlCanvas::~SgGlCanvas() { ReleaseGl(); }

void SgGlCanvas::SetScene(sgviewer::gl::PackedScene scene) {
    scene_ = std::move(scene);
    upload_pending_ = true;
    Refresh(false);
}

void SgGlCanvas::SetCanvasBackground(const wxColour& colour) {
    background_ = colour;
    Refresh(false);
}

void SgGlCanvas::OnSize(wxSizeEvent& event) {
    viewport_dirty_ = true;
    Refresh(false);
    event.Skip();
}

void SgGlCanvas::EnsureContext() {
    if (context_ != nullptr) {
        SetCurrent(*context_);
        return;
    }
    if (!IsDisplaySupported(RequestedAttributes())) {
        capability_ = sgviewer::gl::Capability{};
        capability_.reason = "the display does not support the requested pixel format";
        return;
    }
    context_ = new wxGLContext(this);
    if (!SetCurrent(*context_)) {
        capability_ = sgviewer::gl::Capability{};
        capability_.reason = "the GL context could not be made current";
        return;
    }
    capability_ = sgviewer::gl::ProbeCapability();
    ready_ = capability_.ok;
}

bool SgGlCanvas::InitialiseGl() {
    if (initialised_) return ready_;
    sgviewer::gl::GlApi& api = sgviewer::gl::Api();
    if (!api.loaded) {
        capability_.ok = false;
        capability_.reason = "the GL entry points could not be resolved: " + api.missing;
        ready_ = false;
        return false;
    }
    std::string error;
    program_ = sgviewer::gl::LinkProgram(sgviewer::gl::kVertexShader,
                                        sgviewer::gl::kFragmentShader, &error);
    if (program_ == 0) {
        capability_.ok = false;
        capability_.reason = error.empty() ? "shader link failed" : error;
        ready_ = false;
        return false;
    }
    position_location_ = api.glGetAttribLocation(program_, "a_position");
    colour_location_ = api.glGetAttribLocation(program_, "a_colour");
    viewport_location_ = api.glGetUniformLocation(program_, "u_viewport");
    if (position_location_ < 0 || colour_location_ < 0 || viewport_location_ < 0) {
        capability_.ok = false;
        capability_.reason = "the shader does not expose its position/colour/viewport slots";
        ready_ = false;
        return false;
    }
    api.glGenBuffers(1, &triangle_vbo_);
    api.glGenBuffers(1, &line_vbo_);
    if (triangle_vbo_ == 0 || line_vbo_ == 0) {
        capability_.ok = false;
        capability_.reason = "the driver refused to create a vertex buffer";
        ready_ = false;
        return false;
    }

    // --- text: program, buffer, atlas ---------------------------------------- //
    text_program_ = sgviewer::gl::LinkProgram(sgviewer::gl::kTextVertexShader,
                                              sgviewer::gl::kTextFragmentShader, &error);
    if (text_program_ == 0) {
        // Text is not optional for a usable canvas, but losing only the text pass is still better
        // than refusing the whole backend: the reason says what is missing and the geometry path
        // keeps working (the caller can see it in StatsJson).
        capability_.reason = "text pass unavailable: " + error;
        text_position_location_ = -1;
    } else {
        text_position_location_ = api.glGetAttribLocation(text_program_, "a_position");
        text_uv_location_ = api.glGetAttribLocation(text_program_, "a_uv");
        text_colour_location_ = api.glGetAttribLocation(text_program_, "a_colour");
        text_viewport_location_ = api.glGetUniformLocation(text_program_, "u_viewport");
        text_sampler_location_ = api.glGetUniformLocation(text_program_, "u_atlas");
        if (text_position_location_ < 0 || text_uv_location_ < 0 || text_colour_location_ < 0 ||
            text_viewport_location_ < 0 || text_sampler_location_ < 0) {
            capability_.reason = "the text shader does not expose its slots";
            api.glDeleteProgram(text_program_);
            text_program_ = 0;
        }
    }
    api.glGenBuffers(1, &glyph_vbo_);
    glGenTextures(1, &atlas_texture_);
    glBindTexture(GL_TEXTURE_2D, atlas_texture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // GL_LUMINANCE: one byte per texel, sampled as (l,l,l), and the shader only reads .r.
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, kAtlasSize, kAtlasSize, 0, GL_LUMINANCE,
                 GL_UNSIGNED_BYTE, nullptr);
    initialised_ = true;
    return true;
}

void SgGlCanvas::UploadPending() {
    if (!upload_pending_ || !ready_) return;
    if (scene_.revision == uploaded_revision_) {
        // The scene did not change: the last upload is still valid, and re-uploading it
        // every frame is exactly the cost this prototype is supposed to avoid.
        upload_pending_ = false;
        return;
    }
    sgviewer::gl::GlApi& api = sgviewer::gl::Api();
    const auto started = std::chrono::steady_clock::now();
    api.glBindBuffer(GL_ARRAY_BUFFER, triangle_vbo_);
    api.glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(scene_.triangles.size() *
                                             sizeof(sgviewer::gl::Vertex)),
                     scene_.triangles.empty() ? nullptr : scene_.triangles.data(),
                     GL_DYNAMIC_DRAW);
    api.glBindBuffer(GL_ARRAY_BUFFER, line_vbo_);
    api.glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(scene_.lines.size() * sizeof(sgviewer::gl::Vertex)),
                     scene_.lines.empty() ? nullptr : scene_.lines.data(), GL_DYNAMIC_DRAW);
    api.glBindBuffer(GL_ARRAY_BUFFER, 0);
    triangle_vertices_ = scene_.triangles.size();
    line_vertices_ = scene_.lines.size();
    uploaded_revision_ = scene_.revision;
    upload_pending_ = false;
    ++uploads_;
    uploaded_bytes_ += scene_.bytes();
    last_frame_ms_ = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - started)
                         .count();
}

void SgGlCanvas::SaveNextFrame(const std::string& path) {
    shot_path_ = path;
}

void SgGlCanvas::SetTexts(std::vector<sgviewer::gl::TextRequest> texts) {    pending_texts_ = std::move(texts);
    text_pending_ = true;
    Refresh(false);
}

void SgGlCanvas::ResetAtlas() {
    atlas_entries_.clear();
    atlas_x_ = 1;
    atlas_y_ = 1;
    atlas_row_height_ = 0;
    ++atlas_resets_;
    // The entries are gone, so stale texels can never be sampled; clearing anyway means a mistake
    // shows up as blank text instead of somebody else's label.
    if (atlas_texture_ != 0) {
        const std::vector<unsigned char> black(static_cast<std::size_t>(kAtlasSize) * kAtlasSize, 0);
        glBindTexture(GL_TEXTURE_2D, atlas_texture_);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kAtlasSize, kAtlasSize, GL_LUMINANCE,
                        GL_UNSIGNED_BYTE, black.data());
    }
}

bool SgGlCanvas::AtlasEntry(const sgviewer::gl::TextRequest& request,
                            sgviewer::gl::TextQuad* quad) {
    const std::string key = request.text + "|" + std::to_string(request.px) +
                            (request.bold ? "b" : "") + (request.italic ? "i" : "");
    const auto cached = atlas_entries_.find(key);
    if (cached != atlas_entries_.end()) {
        *quad = cached->second;
        ++atlas_hits_;
        return true;
    }
    ++atlas_misses_;
    const wxFont font(request.px, wxFONTFAMILY_DEFAULT,
                      request.italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL,
                      request.bold ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL);
    const wxString label = wxString::FromUTF8(request.text.c_str());
    int textWidth = 0;
    int textHeight = 0;
    {
        wxBitmap probe(1, 1);
        wxMemoryDC dc(probe);
        dc.SetFont(font);
        dc.GetTextExtent(label, &textWidth, &textHeight);
    }
    // One pixel of padding on each side: linear filtering samples half a texel outside the glyph.
    const int cellWidth = std::max(1, textWidth + 2);
    const int cellHeight = std::max(1, textHeight + 2);
    if (atlas_x_ + cellWidth + 1 >= kAtlasSize) {
        atlas_x_ = 1;
        atlas_y_ += atlas_row_height_ + 1;
        atlas_row_height_ = 0;
    }
    if (atlas_y_ + cellHeight + 1 >= kAtlasSize) ResetAtlas();
    wxBitmap cell(cellWidth, cellHeight, 24);
    {
        wxMemoryDC dc(cell);
        dc.SetBackground(*wxBLACK_BRUSH);
        dc.Clear();
        dc.SetFont(font);
        dc.SetTextForeground(*wxWHITE);
        dc.DrawText(label, 1, 1);
    }
    // GL_LUMINANCE wants one byte per texel and GDI gave us three, so the red channel becomes the
    // coverage: GDI clears to black and draws white, so red *is* the glyph.
    const wxImage image = cell.ConvertToImage();
    std::vector<unsigned char> coverage(static_cast<std::size_t>(cellWidth) * cellHeight);
    const unsigned char* rgb = image.IsOk() ? image.GetData() : nullptr;
    if (rgb == nullptr) return false;
    for (std::size_t index = 0; index < coverage.size(); ++index) coverage[index] = rgb[index * 3];
    glBindTexture(GL_TEXTURE_2D, atlas_texture_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, atlas_x_, atlas_y_, cellWidth, cellHeight, GL_LUMINANCE,
                    GL_UNSIGNED_BYTE, coverage.data());
    ++atlas_uploads_;
    sgviewer::gl::TextQuad entry;
    entry.w = static_cast<float>(cellWidth);
    entry.h = static_cast<float>(cellHeight);
    entry.u0 = static_cast<float>(atlas_x_) / kAtlasSize;
    entry.v0 = static_cast<float>(atlas_y_) / kAtlasSize;
    entry.u1 = static_cast<float>(atlas_x_ + cellWidth) / kAtlasSize;
    entry.v1 = static_cast<float>(atlas_y_ + cellHeight) / kAtlasSize;
    atlas_entries_[key] = entry;
    atlas_x_ += cellWidth + 1;
    atlas_row_height_ = std::max(atlas_row_height_, cellHeight);
    *quad = entry;
    return true;
}

void SgGlCanvas::UploadTexts() {
    if (!text_pending_ || !ready_ || text_program_ == 0) return;
    text_pending_ = false;
    glyph_vertices_.clear();
    glyph_vertices_.reserve(pending_texts_.size() * 6);
    std::size_t quads = 0;
    for (const sgviewer::gl::TextRequest& request : pending_texts_) {
        if (request.text.empty()) continue;
        sgviewer::gl::TextQuad quad;
        if (!AtlasEntry(request, &quad)) continue;
        // The atlas cell has one pixel of padding on each side, so the quad is placed one pixel up
        // and to the left: that puts the glyph itself exactly where wxGraphicsContext would draw it.
        const float x0 = request.x - 1.0f - 0.0f;
        const float y0 = request.y - 1.0f;
        const float x1 = x0 + quad.w;
        const float y1 = y0 + quad.h;        const auto vertex = [&](float px, float py, float u, float v) {
            sgviewer::gl::GlyphVertex glyph;
            glyph.x = px;
            glyph.y = py;
            glyph.u = u;
            glyph.v = v;
            glyph.r = static_cast<std::uint8_t>((request.rgba >> 24) & 0xff);
            glyph.g = static_cast<std::uint8_t>((request.rgba >> 16) & 0xff);
            glyph.b = static_cast<std::uint8_t>((request.rgba >> 8) & 0xff);
            glyph.a = static_cast<std::uint8_t>(request.rgba & 0xff);
            glyph_vertices_.push_back(glyph);
        };
        vertex(x0, y0, quad.u0, quad.v0);
        vertex(x1, y0, quad.u1, quad.v0);
        vertex(x1, y1, quad.u1, quad.v1);
        vertex(x0, y0, quad.u0, quad.v0);
        vertex(x1, y1, quad.u1, quad.v1);
        vertex(x0, y1, quad.u0, quad.v1);
        ++quads;
    }
    text_quads_ = quads;
}

void SgGlCanvas::OnPaint(wxPaintEvent&) {
    wxPaintDC dc(this);
    EnsureContext();
    if (!ready_) {
        // No GL: paint the background so the window shows something and the caller's
        // fallback has a defined state instead of a white or frozen rectangle.
        dc.SetBackground(wxBrush(background_));
        dc.Clear();
        return;
    }
    if (!InitialiseGl()) {
        dc.SetBackground(wxBrush(background_));
        dc.Clear();
        return;
    }
    UploadPending();
    UploadTexts();
    sgviewer::gl::GlApi& api = sgviewer::gl::Api();
    const wxSize size = GetClientSize();
    const int width = size.GetWidth() > 0 ? size.GetWidth() : 1;
    const int height = size.GetHeight() > 0 ? size.GetHeight() : 1;
    if (viewport_dirty_) {
        glViewport(0, 0, width, height);
        viewport_dirty_ = false;
    }
    glClearColor(background_.Red() / 255.0f, background_.Green() / 255.0f,
                 background_.Blue() / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    api.glUseProgram(program_);
    api.glUniform4f(viewport_location_, static_cast<float>(width),
                    static_cast<float>(height), 0.0f, 0.0f);
    draw_calls_ = 0;
    const auto draw_buffer = [&](GLuint buffer, std::size_t count, GLenum mode) {
        if (count == 0) return;
        api.glBindBuffer(GL_ARRAY_BUFFER, buffer);
        api.glEnableVertexAttribArray(static_cast<GLuint>(position_location_));
        api.glVertexAttribPointer(static_cast<GLuint>(position_location_), 2, GL_FLOAT,
                                  GL_FALSE, sizeof(sgviewer::gl::Vertex), nullptr);
        api.glEnableVertexAttribArray(static_cast<GLuint>(colour_location_));
        api.glVertexAttribPointer(
            static_cast<GLuint>(colour_location_), 4, GL_UNSIGNED_BYTE, GL_TRUE,
            sizeof(sgviewer::gl::Vertex),
            reinterpret_cast<const void*>(sizeof(float) * 2));
        glDrawArrays(mode, 0, static_cast<GLsizei>(count));
        api.glDisableVertexAttribArray(static_cast<GLuint>(position_location_));
        api.glDisableVertexAttribArray(static_cast<GLuint>(colour_location_));
        ++draw_calls_;
    };
    draw_buffer(triangle_vbo_, triangle_vertices_, GL_TRIANGLES);
    draw_buffer(line_vbo_, line_vertices_, GL_LINES);
    api.glBindBuffer(GL_ARRAY_BUFFER, 0);

    // Text goes on top of the geometry: labels sit above the boxes and wires they annotate.
    if (text_program_ != 0 && !glyph_vertices_.empty()) {
        api.glUseProgram(text_program_);
        api.glUniform4f(text_viewport_location_, static_cast<float>(width),
                        static_cast<float>(height), 0.0f, 0.0f);
        api.glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, atlas_texture_);
        api.glUniform1i(text_sampler_location_, 0);
        api.glBindBuffer(GL_ARRAY_BUFFER, glyph_vbo_);
        api.glBufferData(GL_ARRAY_BUFFER,
                         static_cast<GLsizeiptr>(glyph_vertices_.size() *
                                                 sizeof(sgviewer::gl::GlyphVertex)),
                         glyph_vertices_.data(), GL_DYNAMIC_DRAW);
        api.glEnableVertexAttribArray(static_cast<GLuint>(text_position_location_));
        api.glVertexAttribPointer(static_cast<GLuint>(text_position_location_), 2, GL_FLOAT,
                                  GL_FALSE, sizeof(sgviewer::gl::GlyphVertex), nullptr);
        api.glEnableVertexAttribArray(static_cast<GLuint>(text_uv_location_));
        api.glVertexAttribPointer(static_cast<GLuint>(text_uv_location_), 2, GL_FLOAT, GL_FALSE,
                                  sizeof(sgviewer::gl::GlyphVertex),
                                  reinterpret_cast<const void*>(sizeof(float) * 2));
        api.glEnableVertexAttribArray(static_cast<GLuint>(text_colour_location_));
        api.glVertexAttribPointer(static_cast<GLuint>(text_colour_location_), 4,
                                  GL_UNSIGNED_BYTE, GL_TRUE,
                                  sizeof(sgviewer::gl::GlyphVertex),
                                  reinterpret_cast<const void*>(sizeof(float) * 4));
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(glyph_vertices_.size()));
        api.glDisableVertexAttribArray(static_cast<GLuint>(text_position_location_));
        api.glDisableVertexAttribArray(static_cast<GLuint>(text_uv_location_));
        api.glDisableVertexAttribArray(static_cast<GLuint>(text_colour_location_));
        api.glBindBuffer(GL_ARRAY_BUFFER, 0);
        ++draw_calls_;
    }
    api.glUseProgram(0);
    drawn_revision_ = uploaded_revision_;
    ++frames_;

    // Read back before SwapBuffers: after the swap the back buffer's contents are undefined.
    if (!shot_path_.empty()) {
        const int shotWidth = width;
        const int shotHeight = height;
        std::vector<unsigned char> pixels(static_cast<std::size_t>(shotWidth) * shotHeight * 3);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, shotWidth, shotHeight, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
        // GL's origin is bottom-left, an image's is top-left.
        std::vector<unsigned char> flipped(pixels.size());
        const std::size_t stride = static_cast<std::size_t>(shotWidth) * 3;
        for (int row = 0; row < shotHeight; ++row) {
            const std::size_t from = static_cast<std::size_t>(shotHeight - 1 - row) * stride;
            std::copy(pixels.begin() + static_cast<std::ptrdiff_t>(from),
                      pixels.begin() + static_cast<std::ptrdiff_t>(from + stride),
                      flipped.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(row) * stride));
        }
        wxImage image(shotWidth, shotHeight, flipped.data(), false);
        image.SaveFile(wxString::FromUTF8(shot_path_.c_str()), wxBITMAP_TYPE_PNG);
        shot_path_.clear();
    }
    SwapBuffers();
}

void SgGlCanvas::ReleaseGl() {
    if (!initialised_) {
        delete context_;
        context_ = nullptr;
        return;
    }
    if (context_ != nullptr && SetCurrent(*context_)) {
        sgviewer::gl::GlApi& api = sgviewer::gl::Api();
        if (api.loaded) {
            if (triangle_vbo_ != 0) api.glDeleteBuffers(1, &triangle_vbo_);
            if (line_vbo_ != 0) api.glDeleteBuffers(1, &line_vbo_);
            if (glyph_vbo_ != 0) api.glDeleteBuffers(1, &glyph_vbo_);
            if (program_ != 0) api.glDeleteProgram(program_);
            if (text_program_ != 0) api.glDeleteProgram(text_program_);
        }
        if (atlas_texture_ != 0) glDeleteTextures(1, &atlas_texture_);
    }
    triangle_vbo_ = line_vbo_ = glyph_vbo_ = program_ = text_program_ = 0;
    atlas_texture_ = 0;
    atlas_entries_.clear();
    glyph_vertices_.clear();
    pending_texts_.clear();
    initialised_ = false;
    delete context_;
    context_ = nullptr;
}

std::string SgGlCanvas::StatsJson() const {
    std::ostringstream out;
    out << "{\"schema\":\"sigflow.ir/perf-gl/1\""
        << ",\"ready\":" << (ready_ ? "true" : "false")
        << ",\"gl_ok\":" << (capability_.ok ? "true" : "false")
        << ",\"reason\":\"" << capability_.reason << "\""
        << ",\"version\":\"" << capability_.version << "\""
        << ",\"renderer\":\"" << capability_.renderer << "\""
        << ",\"max_texture\":" << capability_.max_texture
        << ",\"triangle_vertices\":" << triangle_vertices_
        << ",\"line_vertices\":" << line_vertices_
        << ",\"uploads\":" << uploads_
        << ",\"uploaded_bytes\":" << uploaded_bytes_
        << ",\"frames\":" << frames_
        << ",\"draw_calls_per_frame\":" << draw_calls_
        << ",\"last_upload_ms\":" << last_frame_ms_
        << ",\"drawn_revision\":" << drawn_revision_
        // Text: how many quads the last frame drew, and how the atlas behaved.  A run whose
        // atlas_misses keeps growing has an unbounded label set (every label distinct), which is
        // the case a glyph-per-character atlas would fix and a string atlas cannot.
        << ",\"text_quads\":" << text_quads_
        << ",\"text_pass\":" << (text_program_ != 0 ? "true" : "false")
        << ",\"atlas_uploads\":" << atlas_uploads_
        << ",\"atlas_hits\":" << atlas_hits_
        << ",\"atlas_misses\":" << atlas_misses_
        << ",\"atlas_resets\":" << atlas_resets_
        << "}";
    return out.str();
}
