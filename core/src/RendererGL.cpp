// OpenGL renderer (emulators, Java and indie games): the camera's film pass, photo capture (glReadPixels of the default
// framebuffer's back buffer) and the overlay (ImGui's OpenGL3 backend, or OpenGL2 for legacy contexts). Runs inside
// wglSwapBuffers, with the game's context current.
//
// Film pass: the back buffer is copied into a texture (glCopyTexSubImage2D), then one fullscreen triangle runs
// core/shaders/film.glsl (compiled by the driver: GLSL 330 / 130 / 120 by context version) back into the back buffer.
// Every piece of GL state it touches is saved and put back, so the game never sees a change.
// Depth: GlDepth picks the framebuffer whose depth the game clears most (the window's own, or an FBO); it is copied
// here at SwapBuffers into a depth texture (bottom-up rows: kFilmFlagDepthFlipY) for the film pass, and read back with
// glReadPixels for autofocus and recordings. A recorded frame (replay SourceFrame) brings its own depth (depthMode 1).
#include "GlDepth.h"
#include "Log.h"
#include "Renderer.h"

#include <Windows.h>
#include <gl/GL.h>
#include <imgui.h>
#include <imgui_impl_opengl2.h>
#include <imgui_impl_opengl3.h>

#include "film_glsl.h"  // kFilmGlsl (generated from core/shaders/film.glsl)

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace pm
{
	namespace
	{
		// (Windows' gl.h is OpenGL 1.1: the later enums by value)
		constexpr GLenum kReadFramebufferBinding = 0x8CAA, kDrawFramebufferBinding = 0x8CA6, kReadFramebuffer = 0x8CA8,
		                 kDrawFramebuffer = 0x8CA9, kPixelPackBufferBinding = 0x88ED, kPixelPackBuffer = 0x88EB,
		                 kPixelUnpackBufferBinding = 0x88EF, kPixelUnpackBuffer = 0x88EC, kCurrentProgram = 0x8B8D,
		                 kActiveTexture = 0x84E0, kTexture0 = 0x84C0, kVertexArrayBinding = 0x85B5, kSamplerBinding = 0x8919,
		                 kFramebufferSrgb = 0x8DB9, kRasterizerDiscard = 0x8C89, kSampleAlphaToCoverage = 0x809E,
		                 kClampToEdge = 0x812F, kFragmentShader = 0x8B30, kVertexShader = 0x8B31, kCompileStatus = 0x8B81,
		                 kLinkStatus = 0x8B82, kR16 = 0x822A, kRed = 0x1903, kLuminance16 = 0x8042, kUnpackSkipRows = 0x0CF3,
		                 kUnpackSkipPixels = 0x0CF4, kUnpackRowLength = 0x0CF2;
		using BindFramebufferFn = void(APIENTRY*)(GLenum, GLuint);
		using BindBufferFn = void(APIENTRY*)(GLenum, GLuint);

		struct GlFns
		{
			GLuint(APIENTRY* CreateShader)(GLenum) = nullptr;
			void(APIENTRY* ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*) = nullptr;
			void(APIENTRY* CompileShader)(GLuint) = nullptr;
			void(APIENTRY* GetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
			void(APIENTRY* GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, char*) = nullptr;
			GLuint(APIENTRY* CreateProgram)() = nullptr;
			void(APIENTRY* AttachShader)(GLuint, GLuint) = nullptr;
			void(APIENTRY* LinkProgram)(GLuint) = nullptr;
			void(APIENTRY* GetProgramiv)(GLuint, GLenum, GLint*) = nullptr;
			void(APIENTRY* GetProgramInfoLog)(GLuint, GLsizei, GLsizei*, char*) = nullptr;
			void(APIENTRY* DeleteShader)(GLuint) = nullptr;
			void(APIENTRY* DeleteProgram)(GLuint) = nullptr;
			void(APIENTRY* UseProgram)(GLuint) = nullptr;
			GLint(APIENTRY* GetUniformLocation)(GLuint, const char*) = nullptr;
			void(APIENTRY* Uniform4fv)(GLint, GLsizei, const GLfloat*) = nullptr;
			void(APIENTRY* Uniform1i)(GLint, GLint) = nullptr;
			void(APIENTRY* ActiveTexture)(GLenum) = nullptr;
			// optional (GL 3.0 / 3.3)
			void(APIENTRY* GenVertexArrays)(GLsizei, GLuint*) = nullptr;
			void(APIENTRY* BindVertexArray)(GLuint) = nullptr;
			void(APIENTRY* DeleteVertexArrays)(GLsizei, const GLuint*) = nullptr;
			void(APIENTRY* BindSampler)(GLuint, GLuint) = nullptr;

			template <class T>
			static bool Load(T& fn, const char* name)
			{
				fn = reinterpret_cast<T>(reinterpret_cast<void*>(wglGetProcAddress(name)));
				const auto v = reinterpret_cast<std::intptr_t>(fn);
				if (v >= -1 && v <= 3) fn = nullptr;  // (some drivers return small values instead of null)
				return fn != nullptr;
			}
			bool LoadAll()
			{
				bool ok = Load(CreateShader, "glCreateShader") && Load(ShaderSource, "glShaderSource") && Load(CompileShader, "glCompileShader") &&
				          Load(GetShaderiv, "glGetShaderiv") && Load(GetShaderInfoLog, "glGetShaderInfoLog") && Load(CreateProgram, "glCreateProgram") &&
				          Load(AttachShader, "glAttachShader") && Load(LinkProgram, "glLinkProgram") && Load(GetProgramiv, "glGetProgramiv") &&
				          Load(GetProgramInfoLog, "glGetProgramInfoLog") && Load(DeleteShader, "glDeleteShader") && Load(DeleteProgram, "glDeleteProgram") &&
				          Load(UseProgram, "glUseProgram") && Load(GetUniformLocation, "glGetUniformLocation") && Load(Uniform4fv, "glUniform4fv") &&
				          Load(Uniform1i, "glUniform1i") && Load(ActiveTexture, "glActiveTexture");
				Load(GenVertexArrays, "glGenVertexArrays");
				Load(BindVertexArray, "glBindVertexArray");
				Load(DeleteVertexArrays, "glDeleteVertexArrays");
				Load(BindSampler, "glBindSampler");
				return ok;
			}
		};

		class RendererGL final : public IRenderer
		{
		public:
			explicit RendererGL(HDC dc) : _dc(dc) {}
			const char* Api() const override { return _gl3 ? "OpenGL" : "OpenGL (legacy)"; }

			bool Init(IDXGISwapChain*) override
			{
				const char* ver = reinterpret_cast<const char*>(glGetString(GL_VERSION));
				if (!ver) return false;
				_major = ver[0] - '0';
				_minor = ver[1] == '.' ? ver[2] - '0' : 0;
				_gl3 = _major >= 3 && _major <= 9;
				_bindFb = reinterpret_cast<BindFramebufferFn>(reinterpret_cast<void*>(wglGetProcAddress("glBindFramebuffer")));
				_bindBuf = reinterpret_cast<BindBufferFn>(reinterpret_cast<void*>(wglGetProcAddress("glBindBuffer")));
				const bool ok = _gl3 ? ImGui_ImplOpenGL3_Init(nullptr) : ImGui_ImplOpenGL2_Init();
				log::Info("opengl: context {} ({}), overlay {}", ver, _gl3 ? "OpenGL3 backend" : "OpenGL2 backend", ok ? "ready" : "FAILED");
				_imgui = ok;
				InitFilm();
				if (_gl3 && _bindFb) gldepth::Install();  // scene depth (framebuffer objects: GL 3+)
				return ok;
			}

			void NewFrame() override
			{
				if (_gl3) ImGui_ImplOpenGL3_NewFrame();
				else ImGui_ImplOpenGL2_NewFrame();
			}

			bool Submit(IDXGISwapChain*, const FilmParams& film, const CaptureRequest& cap, const SourceFrame* source, ImDrawData* draw) override
			{
				gldepth::SetInternal(true);  // (our own clears and binds aren't the game's)
				{
					RECT rc{};
					HWND wnd = WindowFromDC(_dc);
					if (wnd && GetClientRect(wnd, &rc)) gldepth::OnSwap(static_cast<std::uint32_t>(rc.right), static_cast<std::uint32_t>(rc.bottom));
				}
				// draw into the default framebuffer (the window), whatever the game left bound
				GLint readFb = 0, drawFb = 0;
				if (_bindFb) {
					glGetIntegerv(kReadFramebufferBinding, &readFb);
					glGetIntegerv(kDrawFramebufferBinding, &drawFb);
					_bindFb(kReadFramebuffer, 0);
					_bindFb(kDrawFramebuffer, 0);
				}
				bool ok = true;
				if (cap.color && cap.beforeFilm) ok = Capture(*cap.color);  // the raw game frame (recording)
				if (_prog) {
					const bool useSource = source && source->rgba && source->w && UploadSource(*source);
					// the game's scene depth: copied for the film pass, probed (autofocus), read back (recording)
					GLuint        liveDepth = 0;
					std::uint32_t liveW = 0, liveH = 0;
					if (!useSource && ((film.enabled > 0.5F && NeedsDepth(film)) || cap.depth || _probeWant)) liveDepth = CopyDepth(cap.depth, liveW, liveH);
					_probeWant = false;
					if (film.enabled > 0.5F || useSource) {
						FilmParams f = film;
						f.apiFlags = kFilmFlagOutFlipY + (useSource ? 0.0F : kFilmFlagSrcFlipY);
						f.depthTexW = f.depthTexH = 0.0F;
						if (useSource && _srcHasDepth) {  // a recorded frame's own depth (log distance)
							f.depthMode = 1.0F;
							f.depthUsedW = f.depthUsedH = 0.0F;
							f.depthTexW = static_cast<float>(_srcDw);
							f.depthTexH = static_cast<float>(_srcDh);
						} else if (liveDepth) {  // the game's device depth (bottom-up rows)
							f.depthTexW = static_cast<float>(liveW);
							f.depthTexH = static_cast<float>(liveH);
							f.apiFlags += kFilmFlagDepthFlipY;
						} else {
							WithoutDepth(f);
						}
						if (f.gradeOn > 0.5F && !UploadLut()) f.gradeOn = 0.0F;
						Pass(f, useSource ? _srcTex : 0, f.depthTexW > 0 ? (useSource ? _srcDepthTex : liveDepth) : 0);
					}
				}
				if (cap.color && !cap.beforeFilm) ok = Capture(*cap.color);  // the developed photo
				if (_prog && film.rotate != 0.0F) {                       // a vertical frame rendered sideways, shown upright
					FilmParams f = film;
					f.apiFlags = kFilmFlagRotate + kFilmFlagSrcFlipY + kFilmFlagOutFlipY;
					Pass(f, 0, 0);
				}
				if (draw && draw->CmdListsCount > 0) {
					if (_gl3) ImGui_ImplOpenGL3_RenderDrawData(draw);
					else ImGui_ImplOpenGL2_RenderDrawData(draw);
				}
				if (_bindFb) {
					_bindFb(kReadFramebuffer, static_cast<GLuint>(readFb));
					_bindFb(kDrawFramebuffer, static_cast<GLuint>(drawFb));
				}
				gldepth::SetInternal(false);
				return ok || !cap.color;
			}

			void SetGradeLut(const GradeLut& lut) override { _lut = lut; }
			void RequestDepthProbe(float u, float v) override
			{
				_probeU = u;
				_probeV = v;
				_probeWant = true;
			}
			bool DepthProbe(float& raw) const override
			{
				if (!_hasProbe) return false;
				raw = _probe;
				return true;
			}
			void BeforeResize() override {}

			void Shutdown() override
			{
				if (_imgui) {
					if (_gl3) ImGui_ImplOpenGL3_Shutdown();
					else ImGui_ImplOpenGL2_Shutdown();
				}
				_imgui = false;
				// (the game's context is current while we're called: our objects belong to it)
				if (wglGetCurrentContext()) {
					if (_prog) _gl.DeleteProgram(_prog);
					GLuint tex[] = { _copyTex, _srcTex, _srcDepthTex, _lutTex, _depthTex };
					for (GLuint t : tex)
						if (t) glDeleteTextures(1, &t);
					if (_vao && _gl.DeleteVertexArrays) _gl.DeleteVertexArrays(1, &_vao);
				}
				_prog = _copyTex = _srcTex = _srcDepthTex = _lutTex = _depthTex = _vao = 0;
				_depthW = _depthH = 0;
			}

		private:
			// ---- film pass ----
			GLuint Compile(GLenum type, const std::string& src)
			{
				const GLuint s = _gl.CreateShader(type);
				const char*  p = src.c_str();
				_gl.ShaderSource(s, 1, &p, nullptr);
				_gl.CompileShader(s);
				GLint okc = 0;
				_gl.GetShaderiv(s, kCompileStatus, &okc);
				if (!okc) {
					char logBuf[2048]{};
					_gl.GetShaderInfoLog(s, sizeof(logBuf) - 1, nullptr, logBuf);
					log::Info("opengl: film {} shader failed: {}", type == kVertexShader ? "vertex" : "fragment", logBuf);
					_gl.DeleteShader(s);
					return 0;
				}
				return s;
			}

			void InitFilm()
			{
				if (!_gl.LoadAll()) {
					log::Info("opengl: no shader entry points (OpenGL {}.{}): film pass unavailable", _major, _minor);
					return;
				}
				// GLSL by context: 330 (3.3+), 130 (3.0-3.2), 120 (legacy 2.x: gl_Vertex from glBegin)
				const bool        v330 = _major > 3 || (_major == 3 && _minor >= 3);
				const std::string head = v330 ? "#version 330\n#define PM_GL3 1\n" : _gl3 ? "#version 130\n#define PM_GL3 1\n" : "#version 120\n";
				_useVao = _gl3 && _gl.GenVertexArrays && _gl.BindVertexArray;
				const std::string vs = head + (_gl3 ? "void main() { vec2 uv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0); }\n"
				                                    : "void main() { gl_Position = gl_Vertex; }\n");
				const GLuint v = Compile(kVertexShader, vs);
				const GLuint f = v ? Compile(kFragmentShader, head + kFilmGlsl) : 0;
				if (v && f) {
					_prog = _gl.CreateProgram();
					_gl.AttachShader(_prog, v);
					_gl.AttachShader(_prog, f);
					_gl.LinkProgram(_prog);
					GLint linked = 0;
					_gl.GetProgramiv(_prog, kLinkStatus, &linked);
					if (!linked) {
						char logBuf[2048]{};
						_gl.GetProgramInfoLog(_prog, sizeof(logBuf) - 1, nullptr, logBuf);
						log::Info("opengl: film program link failed: {}", logBuf);
						_gl.DeleteProgram(_prog);
						_prog = 0;
					}
				}
				if (v) _gl.DeleteShader(v);
				if (f) _gl.DeleteShader(f);
				if (_prog) {
					_locP = _gl.GetUniformLocation(_prog, "P");
					_locSrc = _gl.GetUniformLocation(_prog, "srcTex");
					_locDepth = _gl.GetUniformLocation(_prog, "depthTex");
					_locLut = _gl.GetUniformLocation(_prog, "gradeLut");
					if (_useVao) _gl.GenVertexArrays(1, &_vao);
				}
				while (glGetError() != GL_NO_ERROR) {}  // (ours only: nothing of the game's is pending inside SwapBuffers)
				log::Info("opengl: film pass {} (GLSL {})", _prog ? "ready" : "unavailable", v330 ? 330 : _gl3 ? 130 : 120);
			}

			// The game's GL state that the pass changes.
			struct GlState
			{
				GLint     program = 0, activeTex = 0, vao = 0, unpackBuf = 0, readBuf = 0, polygon[2]{}, viewport[4]{};
				GLint     tex[3]{}, sampler[3]{}, unpack[4]{};
				GLboolean colorMask[4]{}, blend = 0, depth = 0, stencil = 0, scissor = 0, cull = 0, srgb = 0, discard = 0, a2c = 0;
			};
			void SaveState(GlState& s)
			{
				glGetIntegerv(kCurrentProgram, &s.program);
				glGetIntegerv(kActiveTexture, &s.activeTex);
				for (int i = 0; i < 3; ++i) {
					_gl.ActiveTexture(kTexture0 + i);
					glGetIntegerv(GL_TEXTURE_BINDING_2D, &s.tex[i]);
					if (_gl.BindSampler) glGetIntegerv(kSamplerBinding, &s.sampler[i]);
				}
				if (_useVao) glGetIntegerv(kVertexArrayBinding, &s.vao);
				if (_bindBuf) glGetIntegerv(kPixelUnpackBufferBinding, &s.unpackBuf);
				glGetIntegerv(GL_UNPACK_ALIGNMENT, &s.unpack[0]);
				glGetIntegerv(kUnpackRowLength, &s.unpack[1]);
				glGetIntegerv(kUnpackSkipRows, &s.unpack[2]);
				glGetIntegerv(kUnpackSkipPixels, &s.unpack[3]);
				glGetIntegerv(GL_READ_BUFFER, &s.readBuf);
				glGetIntegerv(GL_POLYGON_MODE, s.polygon);
				glGetIntegerv(GL_VIEWPORT, s.viewport);
				glGetBooleanv(GL_COLOR_WRITEMASK, s.colorMask);
				s.blend = glIsEnabled(GL_BLEND);
				s.depth = glIsEnabled(GL_DEPTH_TEST);
				s.stencil = glIsEnabled(GL_STENCIL_TEST);
				s.scissor = glIsEnabled(GL_SCISSOR_TEST);
				s.cull = glIsEnabled(GL_CULL_FACE);
				s.a2c = glIsEnabled(kSampleAlphaToCoverage);
				if (_gl3) {
					s.srgb = glIsEnabled(kFramebufferSrgb);
					s.discard = glIsEnabled(kRasterizerDiscard);
				}
			}
			static void Enable(GLenum cap, GLboolean on)
			{
				if (on) glEnable(cap);
				else glDisable(cap);
			}
			void RestoreState(const GlState& s)
			{
				Enable(GL_BLEND, s.blend);
				Enable(GL_DEPTH_TEST, s.depth);
				Enable(GL_STENCIL_TEST, s.stencil);
				Enable(GL_SCISSOR_TEST, s.scissor);
				Enable(GL_CULL_FACE, s.cull);
				Enable(kSampleAlphaToCoverage, s.a2c);
				if (_gl3) {
					Enable(kFramebufferSrgb, s.srgb);
					Enable(kRasterizerDiscard, s.discard);
				}
				glColorMask(s.colorMask[0], s.colorMask[1], s.colorMask[2], s.colorMask[3]);
				glViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
				glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>(s.polygon[0]));
				glReadBuffer(static_cast<GLenum>(s.readBuf));
				glPixelStorei(GL_UNPACK_ALIGNMENT, s.unpack[0]);
				glPixelStorei(kUnpackRowLength, s.unpack[1]);
				glPixelStorei(kUnpackSkipRows, s.unpack[2]);
				glPixelStorei(kUnpackSkipPixels, s.unpack[3]);
				if (_bindBuf) _bindBuf(kPixelUnpackBuffer, static_cast<GLuint>(s.unpackBuf));
				if (_useVao) _gl.BindVertexArray(static_cast<GLuint>(s.vao));
				for (int i = 2; i >= 0; --i) {
					_gl.ActiveTexture(kTexture0 + i);
					glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(s.tex[i]));
					if (_gl.BindSampler) _gl.BindSampler(static_cast<GLuint>(i), static_cast<GLuint>(s.sampler[i]));
				}
				_gl.ActiveTexture(static_cast<GLenum>(s.activeTex));
				_gl.UseProgram(static_cast<GLuint>(s.program));
			}
			// for our uploads: tightly packed rows from client memory
			void PlainUnpack()
			{
				if (_bindBuf) _bindBuf(kPixelUnpackBuffer, 0);
				glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
				glPixelStorei(kUnpackRowLength, 0);
				glPixelStorei(kUnpackSkipRows, 0);
				glPixelStorei(kUnpackSkipPixels, 0);
			}

			static void TexParams(GLint filter)
			{
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kClampToEdge);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kClampToEdge);
				glTexParameteri(GL_TEXTURE_2D, 0x813D /*GL_TEXTURE_MAX_LEVEL*/, 0);
			}

			// One fullscreen pass into the default framebuffer's back buffer. a_src 0 = a copy of the back buffer.
			void Pass(const FilmParams& f, GLuint a_src, GLuint a_depth)
			{
				RECT rc{};
				HWND wnd = WindowFromDC(_dc);
				if (!wnd || !GetClientRect(wnd, &rc) || rc.right <= 0 || rc.bottom <= 0) return;
				const GLsizei w = rc.right, h = rc.bottom;
				GlState       s;
				SaveState(s);
				PlainUnpack();
				_gl.ActiveTexture(kTexture0);
				if (_gl.BindSampler) _gl.BindSampler(0, 0);
				GLuint src = a_src;
				if (!src) {  // copy the back buffer (raw, display-encoded values)
					if (!_copyTex) glGenTextures(1, &_copyTex);
					glBindTexture(GL_TEXTURE_2D, _copyTex);
					if (_copyW != w || _copyH != h) {
						glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
						TexParams(GL_LINEAR);
						_copyW = w;
						_copyH = h;
					}
					glReadBuffer(GL_BACK);
					glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
					src = _copyTex;
				}
				glBindTexture(GL_TEXTURE_2D, src);
				_gl.ActiveTexture(kTexture0 + 1);
				if (_gl.BindSampler) _gl.BindSampler(1, 0);
				glBindTexture(GL_TEXTURE_2D, a_depth ? a_depth : src);  // (something valid when there's no depth)
				_gl.ActiveTexture(kTexture0 + 2);
				if (_gl.BindSampler) _gl.BindSampler(2, 0);
				glBindTexture(GL_TEXTURE_2D, _lutTex ? _lutTex : src);

				glDisable(GL_BLEND);
				glDisable(GL_DEPTH_TEST);
				glDisable(GL_STENCIL_TEST);
				glDisable(GL_SCISSOR_TEST);
				glDisable(GL_CULL_FACE);
				glDisable(kSampleAlphaToCoverage);
				if (_gl3) {
					glDisable(kFramebufferSrgb);  // our shader encodes sRGB itself, like the game's own values
					glDisable(kRasterizerDiscard);
				}
				glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
				glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
				glViewport(0, 0, w, h);
				_gl.UseProgram(_prog);
				_gl.Uniform4fv(_locP, 16, &f.exposure);
				_gl.Uniform1i(_locSrc, 0);
				_gl.Uniform1i(_locDepth, 1);
				_gl.Uniform1i(_locLut, 2);
				if (_useVao) {
					_gl.BindVertexArray(_vao);
					glDrawArrays(GL_TRIANGLES, 0, 3);
				} else {
					glBegin(GL_TRIANGLES);
					glVertex2f(-1.0F, -1.0F);
					glVertex2f(3.0F, -1.0F);
					glVertex2f(-1.0F, 3.0F);
					glEnd();
				}
				RestoreState(s);
				if (const GLenum e = glGetError(); e != GL_NO_ERROR && _errLogs++ < 5) log::Info("opengl: film pass error 0x{:04X}", static_cast<unsigned>(e));
			}

			// The scene depth (GlDepth's pick) into _depthTex, plus the autofocus texel and a whole readback if asked. Returns
			// the texture (0 = none). GL rows run bottom-up; the readback is flipped to top-down.
			GLuint CopyDepth(const DepthCaptureFn* fn, std::uint32_t& w, std::uint32_t& h)
			{
				const auto c = gldepth::Current();
				if (!c.found || !_bindFb || !_gl3 || !c.w || !c.h) return 0;
				w = c.w;
				h = c.h;
				GlState s;
				SaveState(s);
				PlainUnpack();
				while (glGetError() != GL_NO_ERROR) {}
				_bindFb(kReadFramebuffer, c.fbo);
				_gl.ActiveTexture(kTexture0);
				if (!_depthTex) glGenTextures(1, &_depthTex);
				glBindTexture(GL_TEXTURE_2D, _depthTex);
				if (_depthW != w || _depthH != h) {
					glTexImage2D(GL_TEXTURE_2D, 0, 0x8CAC /*GL_DEPTH_COMPONENT32F*/, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
					TexParams(GL_NEAREST);
					_depthW = w;
					_depthH = h;
				}
				glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
				bool ok = glGetError() == GL_NO_ERROR;
				if (!ok && _depthErrLogs++ < 3) log::Info("opengl depth: couldn't copy framebuffer {}'s depth (multisampled?)", c.fbo);
				if (ok && (_probeWant || fn)) {
					GLint packAlign = 4, packBuf = 0;
					glGetIntegerv(GL_PACK_ALIGNMENT, &packAlign);
					if (_bindBuf) {
						glGetIntegerv(kPixelPackBufferBinding, &packBuf);
						_bindBuf(kPixelPackBuffer, 0);
					}
					glPixelStorei(GL_PACK_ALIGNMENT, 4);
					if (_probeWant && ++_probeTick % 3 == 0) {  // (a synchronous read: not every frame)
						const auto x = static_cast<GLint>(std::clamp(_probeU, 0.0F, 0.9999F) * w), y = static_cast<GLint>(std::clamp(_probeV, 0.0F, 0.9999F) * h);
						float d = -1;
						glReadPixels(x, static_cast<GLint>(h) - 1 - y, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &d);
						if (glGetError() == GL_NO_ERROR && d >= 0) _probe = d, _hasProbe = true;
					}
					if (fn) {
						_depthRaw.resize(static_cast<std::size_t>(w) * h);
						glReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_DEPTH_COMPONENT, GL_FLOAT, _depthRaw.data());
						if (glGetError() == GL_NO_ERROR) {
							_depthFlip.resize(_depthRaw.size());
							for (std::uint32_t y = 0; y < h; ++y)
								std::memcpy(_depthFlip.data() + static_cast<std::size_t>(y) * w, _depthRaw.data() + static_cast<std::size_t>(h - 1 - y) * w, w * sizeof(float));
							(*fn)(reinterpret_cast<const std::uint8_t*>(_depthFlip.data()), w * 4, w, h, DXGI_FORMAT_R32_FLOAT);
						}
					}
					glPixelStorei(GL_PACK_ALIGNMENT, packAlign);
					if (_bindBuf) _bindBuf(kPixelPackBuffer, static_cast<GLuint>(packBuf));
				}
				_bindFb(kReadFramebuffer, 0);  // (Submit put the game's bindings aside and restores them)
				RestoreState(s);
				while (glGetError() != GL_NO_ERROR) {}
				gldepth::SetCopied(ok);
				return ok ? _depthTex : 0;
			}

			bool UploadSource(const SourceFrame& sf)
			{
				GlState s;
				SaveState(s);
				PlainUnpack();
				_gl.ActiveTexture(kTexture0);
				// (re)allocates when the size changes; true = the texture is new and must be filled
				auto ensure = [&](GLuint& tex, std::uint32_t& tw, std::uint32_t& th, std::uint32_t w, std::uint32_t h, GLint ifmt, GLenum fmt, GLenum type, GLint filter) {
					if (!tex) glGenTextures(1, &tex);
					glBindTexture(GL_TEXTURE_2D, tex);
					if (tw == w && th == h) return false;
					glTexImage2D(GL_TEXTURE_2D, 0, ifmt, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, fmt, type, nullptr);
					TexParams(filter);
					tw = w;
					th = h;
					return true;
				};
				const bool newFrame = sf.version != _srcVersion;
				if (ensure(_srcTex, _srcW, _srcH, sf.w, sf.h, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR) || newFrame)
					glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(sf.w), static_cast<GLsizei>(sf.h), GL_RGBA, GL_UNSIGNED_BYTE, sf.rgba);
				_srcHasDepth = sf.depth && sf.dw && sf.dh;
				if (_srcHasDepth) {  // 16-bit log distance (replay::EncodeDistance), read unfiltered
					const GLenum fmt = _gl3 ? kRed : GL_LUMINANCE;
					if (ensure(_srcDepthTex, _srcDw, _srcDh, sf.dw, sf.dh, _gl3 ? kR16 : kLuminance16, fmt, GL_UNSIGNED_SHORT, GL_NEAREST) || newFrame)
						glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(sf.dw), static_cast<GLsizei>(sf.dh), fmt, GL_UNSIGNED_SHORT, sf.depth);
				}
				_srcVersion = sf.version;
				RestoreState(s);
				return true;
			}

			bool UploadLut()
			{
				if (!_lut.rgba || _lut.n < 2) return false;
				if (_lutTex && _lutVersion == _lut.version) return true;
				GlState s;
				SaveState(s);
				PlainUnpack();
				_gl.ActiveTexture(kTexture0);
				if (!_lutTex) glGenTextures(1, &_lutTex);
				glBindTexture(GL_TEXTURE_2D, _lutTex);
				const auto w = static_cast<GLsizei>(_lut.n * _lut.n), h = static_cast<GLsizei>(_lut.n);
				if (_lutN != _lut.n) {
					glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
					TexParams(GL_LINEAR);
					_lutN = _lut.n;
				}
				glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, _lut.rgba);
				_lutVersion = _lut.version;
				RestoreState(s);
				return true;
			}

			bool Capture(const CaptureFn& fn)
			{
				RECT rc{};
				HWND wnd = WindowFromDC(_dc);
				if (!wnd || !GetClientRect(wnd, &rc)) return false;
				const auto w = static_cast<std::uint32_t>(rc.right), h = static_cast<std::uint32_t>(rc.bottom);
				if (!w || !h) return false;
				GLint packAlign = 4, readBuf = 0, packBuf = 0;
				glGetIntegerv(GL_PACK_ALIGNMENT, &packAlign);
				glGetIntegerv(GL_READ_BUFFER, &readBuf);
				if (_bindBuf) {
					glGetIntegerv(kPixelPackBufferBinding, &packBuf);
					_bindBuf(kPixelPackBuffer, 0);
				}
				glPixelStorei(GL_PACK_ALIGNMENT, 1);
				glReadBuffer(GL_BACK);
				_raw.resize(static_cast<std::size_t>(w) * h * 4);
				glReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, _raw.data());
				glPixelStorei(GL_PACK_ALIGNMENT, packAlign);
				glReadBuffer(static_cast<GLenum>(readBuf));
				if (_bindBuf) _bindBuf(kPixelPackBuffer, static_cast<GLuint>(packBuf));
				if (glGetError() != GL_NO_ERROR) return false;
				// OpenGL rows run bottom-up: flip, and make alpha opaque (some games leave it 0)
				_flip.resize(_raw.size());
				const std::size_t row = static_cast<std::size_t>(w) * 4;
				for (std::uint32_t y = 0; y < h; ++y) {
					std::memcpy(_flip.data() + y * row, _raw.data() + (h - 1 - y) * row, row);
					for (std::size_t x = 3; x < row; x += 4) _flip[y * row + x] = 255;
				}
				fn(_flip.data(), static_cast<std::uint32_t>(row), w, h, PixelFormat::RGBA8);
				return true;
			}

			HDC                       _dc;
			int                       _major = 0, _minor = 0;
			bool                      _gl3 = true, _imgui = false, _useVao = false;
			BindFramebufferFn         _bindFb = nullptr;
			BindBufferFn              _bindBuf = nullptr;
			std::vector<std::uint8_t> _raw, _flip;
			// film pass
			GlFns         _gl;
			GLuint        _prog = 0, _vao = 0, _copyTex = 0, _srcTex = 0, _srcDepthTex = 0, _lutTex = 0;
			GLint         _locP = -1, _locSrc = -1, _locDepth = -1, _locLut = -1;
			GLsizei       _copyW = 0, _copyH = 0;
			std::uint32_t _srcW = 0, _srcH = 0, _srcDw = 0, _srcDh = 0, _lutN = 0;
			std::uint64_t _srcVersion = ~0ULL, _lutVersion = 0;
			bool          _srcHasDepth = false;
			GradeLut      _lut;
			int           _errLogs = 0;
			// live depth (GlDepth)
			GLuint             _depthTex = 0;
			std::uint32_t      _depthW = 0, _depthH = 0;
			std::vector<float> _depthRaw, _depthFlip;
			float              _probeU = 0.5F, _probeV = 0.5F, _probe = 0.0F;
			bool               _probeWant = false, _hasProbe = false;
			unsigned           _probeTick = 0;
			int                _depthErrLogs = 0;
		};
	}

	std::unique_ptr<IRenderer> CreateRendererGL(HDC dc) { return std::make_unique<RendererGL>(dc); }
}
