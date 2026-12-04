// Input Layout Guard - Copyright (C) 2026 neoscox
// SPDX-License-Identifier: GPL-3.0-or-later

#include "PCH.h"

#include <d3d11.h>
#include <MinHook.h>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// Input Layout Guard
//
// Skyrim builds D3D11 input layouts lazily and caches them by vertex-format key (the mesh's vertex description masked by
// the vertex shader's input mask). The key does not identify the shader, and a FAILED creation is cached as NULL.
// One mesh whose shader needs an attribute its vertex data lacks (typically NORMAL/BINORMAL on a normal-less facegen or
// head-part shape that is missing the Model_Space_Normals flag) therefore makes CreateInputLayout fail, and the NULL it
// leaves behind is then bound for every other mesh with the same vertex format for the rest of the session: vanilla NPC
// faces render black indoors and sky-coloured outdoors, at random per launch depending on draw order.
//
// This plugin catches that failure at its source. When the engine's CreateInputLayout call fails, it reads the vertex
// shader's input signature, adds the attributes the mesh does not provide as elements on an unused input slot (an unbound
// slot reads as zero in D3D11), and creates the layout again. The cache then holds a valid layout: other meshes keep
// rendering normally, and only the broken mesh itself renders with zeroed missing attributes. Every failure is logged
// with the mesh, its owner and plugin, so the bad asset can be fixed.
//
// The same cache can also hold a layout that was created fine but filed under the wrong key. When a particle system is
// drawn, the engine builds the particle's own layout (40-byte vertices) while its record of the current vertex format
// still holds the format of the mesh drawn just before, and the particle layout is cached under that mesh format. Every
// later mesh of that format is then drawn with the particle layout: positions line up, but UVs, normals and colours are
// read from the wrong bytes (right shape, garbled colours on wards, spell impacts, smoke, drips). Which format is hit
// depends on what happens to be drawn first after loading, so it looks tied to one save and lasts until the game is
// restarted. With bFixVertexLayout the plugin checks, at the first draw of each mesh, that the bound layout reads the
// vertex data at the byte offsets the mesh's own vertex description declares. If it does not, that draw gets a layout
// that does: one the engine built for that format, or one assembled from it for the shader in use.

namespace
{
	constexpr UINT kDummySlot = 15;  // the engine binds vertex streams 0 and 1 only

	struct Config
	{
		bool repair = true;
		bool consoleNotify = true;
		bool fixVertexLayout = true;
		int  logLevel = 0;  // 0 problems and fixes, 1 + details of each fix, 2 + every layout the engine creates
		bool perfLog = false;  // log the vertex layout check's own cost every 5 s (timing it costs time too)
	} g_cfg;

	bool LogOn(spdlog::level::level_enum a_level)
	{
		auto* log = spdlog::default_logger_raw();
		return log && log->should_log(a_level);
	}

	std::string Hex(std::uint64_t v) { return std::format("0x{:X}", v); }

	std::uint32_t Crc32(const std::uint8_t* d, std::size_t n)
	{
		static std::uint32_t table[256] = {};
		if (!table[1]) {
			for (std::uint32_t i = 0; i < 256; ++i) {
				std::uint32_t r = i;
				for (int k = 0; k < 8; ++k) {
					r = (r & 1) ? (r >> 1) ^ 0xEDB88320u : r >> 1;
				}
				table[i] = r;
			}
		}
		std::uint32_t c = 0xFFFFFFFFu;
		for (std::size_t i = 0; i < n; ++i) {
			c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
		}
		return ~c;
	}

	std::string ModuleOf(const void* a_addr)
	{
		HMODULE h = nullptr;
		if (!a_addr || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
							reinterpret_cast<LPCWSTR>(a_addr), &h) ||
			!h) {
			return "?";
		}
		wchar_t path[MAX_PATH]{};
		GetModuleFileNameW(h, path, MAX_PATH);
		std::wstring_view w(path);
		const auto        slash = w.find_last_of(L"\\/");
		std::string       out;
		for (wchar_t c : (slash == std::wstring_view::npos ? w : w.substr(slash + 1))) {
			out.push_back(static_cast<char>(c < 128 ? c : '?'));
		}
		return std::format("{}+0x{:X}", out, reinterpret_cast<std::uintptr_t>(a_addr) - reinterpret_cast<std::uintptr_t>(h));
	}

	bool IsEngineAddress(const void* a_addr)
	{
		const auto  base = REL::Module::get().base();
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
		const auto  a = reinterpret_cast<std::uintptr_t>(a_addr);
		return a >= base && a < base + nt->OptionalHeader.SizeOfImage;
	}

	// ---- What is being drawn: the last shader pass set up on this thread ------------------------------------------------
	thread_local RE::BSGeometry* t_geometry = nullptr;
	thread_local const char*     t_shader = nullptr;
	thread_local bool            t_fresh = false;  // a pass was set up and no draw has consumed it yet

	using SetupGeometry_t = void (*)(RE::BSShader*, RE::BSRenderPass*, std::uint32_t);

	template <int N>
	struct SetupGeometryHook
	{
		static inline SetupGeometry_t orig = nullptr;
		static inline const char*     name = nullptr;
		static void                   Thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			t_geometry = a_pass ? a_pass->geometry : nullptr;
			t_shader = name;
			t_fresh = true;
			orig(a_shader, a_pass, a_flags);
		}
	};

	template <int N>
	void HookSetupGeometry(std::uintptr_t a_vtbl, const char* a_name)
	{
		auto** slot = reinterpret_cast<void**>(a_vtbl) + 6;  // BSShader::SetupGeometry
		DWORD  old = 0;
		VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
		SetupGeometryHook<N>::orig = reinterpret_cast<SetupGeometry_t>(*slot);
		SetupGeometryHook<N>::name = a_name;
		*slot = reinterpret_cast<void*>(&SetupGeometryHook<N>::Thunk);
		VirtualProtect(slot, sizeof(void*), old, &old);
	}

	// Describes a geometry and its owning reference into a plain buffer. SEH-guarded: the pointer comes from a render pass
	// and is only read here, never kept.
	void DescribeGeometryRaw(RE::BSGeometry* g, char* out, std::size_t n)
	{
		__try {
			if (!g) {
				snprintf(out, n, "(no shader pass recorded on this thread)");
				return;
			}
			const char* shape = g->name.c_str();
			const char* tex = nullptr;
			auto*       sp = g->GetGeometryRuntimeData().shaderProperty.get();
			auto*       lsp = sp ? netimmerse_cast<RE::BSLightingShaderProperty*>(sp) : nullptr;
			if (lsp && lsp->material) {
				auto* m = static_cast<RE::BSLightingShaderMaterialBase*>(lsp->material);
				if (m->textureSet) {
					tex = m->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
				}
			}
			RE::TESObjectREFR* owner = nullptr;
			const char*        root = nullptr;
			for (RE::NiAVObject* o = g; o; o = o->parent) {
				root = o->name.c_str();
				if (!owner) {
					owner = o->GetUserData();
				}
			}
			int w = snprintf(out, n, "mesh shape '%s' (diffuse '%s', shader flags 0x%llX, root node '%s')", shape ? shape : "?", tex ? tex : "",
				sp ? static_cast<unsigned long long>(sp->flags.underlying()) : 0ull, root ? root : "?");
			if (owner && w > 0 && static_cast<std::size_t>(w) < n) {
				auto* base = owner->GetBaseObject();
				auto* rf = owner->GetFile(0);
				auto* bf = base ? base->GetFile(0) : nullptr;
				const char* nm = owner->GetDisplayFullName();
				snprintf(out + w, n - w, " on '%s' ref %08X [%s] base %08X [%s]", nm ? nm : "", owner->GetFormID(), rf ? rf->GetFilename().data() : "?",
					base ? base->GetFormID() : 0u, bf ? bf->GetFilename().data() : "?");
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			snprintf(out, n, "(mesh could not be read)");
		}
	}

	// An effect's textures and the names of the nodes above it: which NIF, art object or equipped item it belongs to.
	void EffectIdentityRaw(RE::BSGeometry* g, char* out, std::size_t n)
	{
		__try {
			out[0] = 0;
			if (!g) {
				return;
			}
			std::size_t used = 0;
			auto*       sp = g->GetGeometryRuntimeData().shaderProperty.get();
			auto*       esp = sp ? netimmerse_cast<RE::BSEffectShaderProperty*>(sp) : nullptr;
			if (esp && esp->material) {
				auto*       m = static_cast<RE::BSEffectShaderMaterial*>(esp->material);
				const char* src = m->sourceTexturePath.c_str();
				const char* gry = m->greyscaleTexturePath.c_str();
				const int   w = snprintf(out, n, "texture '%s' palette '%s' |", src ? src : "", gry ? gry : "");
				used = w > 0 ? static_cast<std::size_t>(w) : 0;
			}
			int depth = 0;
			for (RE::NiAVObject* o = g->parent; o && depth < 10 && used + 1 < n; o = o->parent, ++depth) {
				const char* nm = o->name.c_str();
				const int   w = snprintf(out + used, n - used, " < '%s'", nm ? nm : "");
				used += w > 0 ? static_cast<std::size_t>(w) : 0;
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			snprintf(out, n, "?");
		}
	}

	bool ReadVertexDesc(RE::BSGeometry* g, std::uint64_t& a_out)
	{
		__try {
			std::memcpy(&a_out, &g->GetGeometryRuntimeData().vertexDesc, sizeof(a_out));
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	std::uint64_t EngineVertexDesc()
	{
		auto* ss = RE::BSGraphics::RendererShadowState::GetSingleton();
		return ss ? ss->GetRuntimeData().vertexDesc : 0;
	}

	// ---- Vertex shader input signature (DXBC ISGN chunk) ----------------------------------------------------------------
	struct SigElement
	{
		const char*   name;
		std::uint32_t index;
		std::uint32_t componentType;  // 1 uint, 2 sint, 3 float
		std::uint32_t reg;
	};

	std::vector<SigElement> ReadInputSignature(const void* a_bc, SIZE_T a_len)
	{
		std::vector<SigElement> out;
		const auto*             b = static_cast<const std::uint8_t*>(a_bc);
		if (!b || a_len < 32 || std::memcmp(b, "DXBC", 4) != 0) {
			return out;
		}
		auto rd = [&](std::size_t o) -> std::uint32_t {
			std::uint32_t v = 0;
			if (o + 4 <= a_len) {
				std::memcpy(&v, b + o, 4);
			}
			return v;
		};
		const auto chunks = rd(28);
		for (std::uint32_t c = 0; c < chunks && 32 + 4 * c + 4 <= a_len; ++c) {
			const auto off = rd(32 + 4 * c);
			if (off + 8 > a_len || std::memcmp(b + off, "ISGN", 4) != 0) {
				continue;
			}
			const auto data = off + 8;
			const auto count = rd(data);
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto e = data + 8 + 24 * i;
				if (e + 24 > a_len) {
					break;
				}
				const auto nameOff = rd(e);
				const auto sysValue = rd(e + 8);
				if (sysValue != 0 || data + nameOff >= a_len) {
					continue;  // SV_VertexID etc. come from the pipeline, not the layout
				}
				out.push_back({ reinterpret_cast<const char*>(b + data + nameOff), rd(e + 4), rd(e + 12), rd(e + 16) });
			}
		}
		return out;
	}

	// Two shaders with the same signature text read the same semantics from the same registers: a layout built for one
	// fits the other.
	std::string SignatureText(const void* a_bc, SIZE_T a_len)
	{
		std::string s;
		for (auto& e : ReadInputSignature(a_bc, a_len)) {
			std::string nm(e.name);
			for (auto& ch : nm) {
				ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
			}
			s += std::format("{}{}:r{}:t{};", nm, e.index, e.reg, e.componentType);
		}
		return s;
	}

	DXGI_FORMAT DummyFormat(std::uint32_t a_componentType)
	{
		switch (a_componentType) {
		case 1:
			return DXGI_FORMAT_R32G32B32A32_UINT;
		case 2:
			return DXGI_FORMAT_R32G32B32A32_SINT;
		default:
			return DXGI_FORMAT_R32G32B32A32_FLOAT;
		}
	}

	std::string Describe(const D3D11_INPUT_ELEMENT_DESC* e, UINT n, bool a_formats = false)
	{
		std::string s;
		for (UINT i = 0; i < n; ++i) {
			s += std::format("{}{}@{}+{}", e[i].SemanticName ? e[i].SemanticName : "?", e[i].SemanticIndex, e[i].InputSlot, e[i].AlignedByteOffset);
			s += a_formats ? std::format(" fmt {} ", static_cast<int>(e[i].Format)) : std::string(" ");
		}
		return s;
	}

	// ---- Records of every layout and vertex shader created (bFixVertexLayout, iLogLevel 2) ----------------------------
	struct LayoutRec
	{
		std::vector<std::string>              names;  // owns the semantic strings
		std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
		std::string                           sig;           // input signature of the shader it was created against
		std::uint64_t                         engineVd = 0;  // the engine's current vertex format at creation
		std::uint64_t                         geomVd = 0;    // the vertex format of the geometry being drawn at creation
		bool                                  geomKnown = false;
		std::string                           creator;  // what was being drawn
	};
	struct VsRec
	{
		std::string               sig;
		std::vector<std::uint8_t> code;
	};
	std::mutex                                        g_recLock;
	std::unordered_map<ID3D11InputLayout*, LayoutRec> g_layouts;     // under g_recLock
	std::unordered_map<ID3D11VertexShader*, VsRec>    g_vs;          // under g_recLock
	std::atomic<std::uint32_t>                        g_epoch{ 1 };  // bumped by every creation: pointers may be reused
	std::atomic<std::uint32_t>                        g_layoutEpoch{ 1 };  // bumped by every layout creation only

	// A layout is "true to its format" when the engine and the geometry agreed on the vertex format at its creation.
	bool TrueTo(const LayoutRec& a_rec, std::uint64_t a_vd) { return a_rec.geomKnown && a_rec.engineVd == a_vd && a_rec.geomVd == a_vd; }

	void RecordLayout(ID3D11InputLayout* a_il, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* bc, SIZE_T bcl)
	{
		LayoutRec r;
		r.names.reserve(n);
		for (UINT i = 0; i < n; ++i) {
			r.names.emplace_back(e[i].SemanticName ? e[i].SemanticName : "");
		}
		r.elements.assign(e, e + n);
		for (UINT i = 0; i < n; ++i) {
			r.elements[i].SemanticName = r.names[i].c_str();
		}
		r.sig = SignatureText(bc, bcl);
		r.engineVd = EngineVertexDesc();
		r.geomKnown = t_geometry && ReadVertexDesc(t_geometry, r.geomVd);
		char mesh[768];
		DescribeGeometryRaw(t_geometry, mesh, sizeof(mesh));
		r.creator = std::format("{} [{} shader]", mesh, t_shader ? t_shader : "?");
		if (LogOn(spdlog::level::trace)) {
			logger::trace("layout {} created: {}| engine vertexDesc {} | while drawing {} (vertexDesc {})", static_cast<const void*>(a_il), Describe(e, n, true),
				Hex(r.engineVd), r.creator, r.geomKnown ? Hex(r.geomVd) : std::string("?"));
			if (t_shader && t_shader[0] == 'E') {
				char ident[1024];
				EffectIdentityRaw(t_geometry, ident, sizeof(ident));
				logger::trace("    effect {}", ident);
			}
		}
		std::scoped_lock l(g_recLock);
		g_layouts[a_il] = std::move(r);  // a recycled pointer simply replaces the old entry
		g_epoch.fetch_add(1, std::memory_order_relaxed);
		g_layoutEpoch.fetch_add(1, std::memory_order_relaxed);
	}

	// ---- CreateInputLayout guard -----------------------------------------------------------------------------------------
	using CreateInputLayout_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**);
	CreateInputLayout_t g_orig = nullptr;

	std::mutex                      g_seenLock;
	std::unordered_set<std::string> g_seen;
	std::atomic<std::uint32_t>      g_failures{ 0 }, g_repaired{ 0 };
	std::atomic<std::uint64_t>      g_swaps{ 0 };

	// ---- Per-shader variants of a repaired layout -------------------------------------------------------------------------
	// The engine's layout cache is keyed by vertex format, not by shader, so the layout we repaired for the broken mesh's
	// shader is later bound for every other shader drawing that vertex format (e.g. vanilla faces). A layout built against
	// one shader's input signature does not fit another's register assignment, so those draws break the same way a NULL
	// layout does. Whenever the engine binds a repaired layout we therefore substitute a layout built for the vertex shader
	// actually in use, created once per shader from the same vertex elements.
	struct Repaired
	{
		std::vector<std::string>                                  names;     // owns the semantic strings
		std::vector<D3D11_INPUT_ELEMENT_DESC>                     elements;  // the engine's original elements
		std::unordered_map<const void*, ID3D11InputLayout*>       perShader;
	};
	constexpr std::size_t                             kMaxRepaired = 32;
	std::array<std::atomic<ID3D11InputLayout*>, kMaxRepaired> g_repairedIL{};
	std::atomic<std::size_t>                          g_repairedCount{ 0 };
	std::mutex                                        g_repLock;
	std::unordered_map<ID3D11InputLayout*, Repaired>  g_rep;

	void RememberRepaired(ID3D11InputLayout* a_il, const D3D11_INPUT_ELEMENT_DESC* e, UINT n)
	{
		std::scoped_lock l(g_repLock);
		const auto       idx = g_repairedCount.load();
		if (idx >= kMaxRepaired) {
			return;
		}
		auto& r = g_rep[a_il];
		r.names.reserve(n);
		for (UINT i = 0; i < n; ++i) {
			r.names.emplace_back(e[i].SemanticName ? e[i].SemanticName : "");
		}
		r.elements.assign(e, e + n);
		for (UINT i = 0; i < n; ++i) {
			r.elements[i].SemanticName = r.names[i].c_str();
		}
		g_repairedIL[idx].store(a_il);
		g_repairedCount.store(idx + 1);
	}

	void Notify(std::string a_msg)
	{
		if (!g_cfg.consoleNotify) {
			return;
		}
		if (auto* tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask([msg = std::move(a_msg)] {
				if (auto* console = RE::ConsoleLog::GetSingleton()) {
					console->Print(msg.c_str());
				}
			});
		}
	}

	HRESULT STDMETHODCALLTYPE HkCreateInputLayout(ID3D11Device* d, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* bc, SIZE_T bcl,
		ID3D11InputLayout** out)
	{
		const auto hr = g_orig(d, e, n, bc, bcl, out);
		if (SUCCEEDED(hr) && e && bc && out && *out && (g_cfg.fixVertexLayout || g_cfg.logLevel >= 2)) {
			RecordLayout(*out, e, n, bc, bcl);
		}
		if (SUCCEEDED(hr) || !e || !bc) {
			return hr;
		}
		void* const ret = _ReturnAddress();
		const bool  fromEngine = IsEngineAddress(ret);
		++g_failures;

		// what the shader wants that the mesh does not have
		std::vector<SigElement> missing;
		for (auto& s : ReadInputSignature(bc, bcl)) {
			bool found = false;
			for (UINT i = 0; i < n && !found; ++i) {
				found = e[i].SemanticName && _stricmp(e[i].SemanticName, s.name) == 0 && e[i].SemanticIndex == s.index;
			}
			if (!found) {
				missing.push_back(s);
			}
		}
		std::string missingStr;
		for (auto& m : missing) {
			missingStr += std::format("{}{} ", m.name, m.index);
		}

		char mesh[768];
		DescribeGeometryRaw(t_geometry, mesh, sizeof(mesh));
		const auto vdesc = EngineVertexDesc();
		const auto vsCrc = Crc32(static_cast<const std::uint8_t*>(bc), bcl);

		HRESULT fixed = hr;
		if (g_cfg.repair && fromEngine && !missing.empty()) {
			std::vector<D3D11_INPUT_ELEMENT_DESC> elems(e, e + n);
			for (auto& m : missing) {
				elems.push_back({ m.name, m.index, DummyFormat(m.componentType), kDummySlot, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 });
			}
			fixed = g_orig(d, elems.data(), static_cast<UINT>(elems.size()), bc, bcl, out);
			if (SUCCEEDED(fixed) && out && *out) {
				++g_repaired;
				RememberRepaired(*out, e, n);
			}
		}

		const auto key = std::format("{:08X}|{}", vsCrc, Describe(e, n));
		bool       first = false;
		{
			std::scoped_lock l(g_seenLock);
			first = g_seen.insert(key).second;
		}
		if (first) {
			logger::warn("CreateInputLayout FAILED (hr=0x{:08X}) called from {}", static_cast<std::uint32_t>(hr), ModuleOf(ret));
			logger::warn("    while drawing: {} [{} shader]", mesh, t_shader ? t_shader : "?");
			logger::warn("    vertex data provides: {}| vertexDesc {}", Describe(e, n), Hex(vdesc));
			logger::warn("    vertex shader (crc {:08X}, {} bytes) also needs: {}", vsCrc, bcl, missingStr.empty() ? "(nothing missing - other mismatch)" : missingStr);
			if (SUCCEEDED(fixed)) {
				logger::warn("    REPAIRED: layout rebuilt with the missing inputs reading zero (slot {}); other shaders drawing this vertex format get their own layout.",
					kDummySlot);
			} else if (!g_cfg.repair) {
				logger::warn("    not repaired (bRepair=0): the engine caches this failure and every mesh sharing this vertex format may render wrong this session.");
			} else if (!fromEngine) {
				logger::warn("    not repaired: the call did not come from the game engine.");
			} else {
				logger::warn("    repair FAILED (hr=0x{:08X}): the engine caches this failure.", static_cast<std::uint32_t>(fixed));
			}
			Notify(std::format("InputLayoutGuard: broken mesh {} - {}", SUCCEEDED(fixed) ? "repaired" : "NOT repaired", mesh));
		}
		return fixed;
	}

	// ---- CreateVertexShader: remember each shader's input signature and bytecode (bFixVertexLayout) --------------------
	using CreateVS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
	CreateVS_t g_origCreateVS = nullptr;

	HRESULT STDMETHODCALLTYPE HkCreateVS(ID3D11Device* d, const void* bc, SIZE_T len, ID3D11ClassLinkage* cl, ID3D11VertexShader** out)
	{
		const auto hr = g_origCreateVS(d, bc, len, cl, out);
		if (SUCCEEDED(hr) && bc && out && *out) {
			VsRec v;
			v.sig = SignatureText(bc, len);
			v.code.assign(static_cast<const std::uint8_t*>(bc), static_cast<const std::uint8_t*>(bc) + len);
			std::scoped_lock l(g_recLock);
			g_vs[*out] = std::move(v);  // a recycled pointer replaces the old entry
			g_epoch.fetch_add(1, std::memory_order_relaxed);
		}
		return hr;
	}

	// ---- IASetInputLayout: swap a repaired layout for the variant matching the current vertex shader ----------------------
	using IASetInputLayout_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11InputLayout*);
	ID3D11Device*      g_device = nullptr;
	IASetInputLayout_t g_ilOrig0 = nullptr;
	IASetInputLayout_t g_ilOrig1 = nullptr;

	ID3D11InputLayout* VariantFor(ID3D11InputLayout* a_il)
	{
		auto* ss = RE::BSGraphics::RendererShadowState::GetSingleton();
		auto* vs = ss ? ss->GetRuntimeData().currentVertexShader : nullptr;
		if (!vs || vs->byteCodeSize < 32 || std::memcmp(vs->rawBytecode, "DXBC", 4) != 0) {
			return a_il;
		}
		std::scoped_lock l(g_repLock);
		auto             it = g_rep.find(a_il);
		if (it == g_rep.end()) {
			return a_il;
		}
		auto& r = it->second;
		if (auto v = r.perShader.find(vs); v != r.perShader.end()) {
			return v->second ? v->second : a_il;
		}
		// first bind with this shader: build its own layout from the same vertex elements
		std::vector<D3D11_INPUT_ELEMENT_DESC> elems = r.elements;
		std::string                           added;
		for (auto& s : ReadInputSignature(vs->rawBytecode, vs->byteCodeSize)) {
			bool found = false;
			for (auto& el : r.elements) {
				found = found || (_stricmp(el.SemanticName, s.name) == 0 && el.SemanticIndex == s.index);
			}
			if (!found) {
				elems.push_back({ s.name, s.index, DummyFormat(s.componentType), kDummySlot, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 });
				added += std::format("{}{} ", s.name, s.index);
			}
		}
		ID3D11InputLayout* v = nullptr;
		const auto         hr = g_orig(g_device, elems.data(), static_cast<UINT>(elems.size()), vs->rawBytecode, vs->byteCodeSize, &v);
		r.perShader[vs] = SUCCEEDED(hr) ? v : nullptr;
		logger::info("    variant for vertex shader crc {:08X}: {} (hr=0x{:08X}){}", Crc32(vs->rawBytecode, vs->byteCodeSize),
			SUCCEEDED(hr) ? "created" : "FAILED, keeping repaired layout", static_cast<std::uint32_t>(hr),
			added.empty() ? "" : std::format(", zero-filled: {}", added));
		return SUCCEEDED(hr) ? v : a_il;
	}

	inline ID3D11InputLayout* MaybeSwap(ID3D11InputLayout* a_il)
	{
		const auto count = g_repairedCount.load(std::memory_order_acquire);
		if (!a_il || count == 0) {
			return a_il;
		}
		for (std::size_t i = 0; i < count; ++i) {
			if (g_repairedIL[i].load(std::memory_order_relaxed) == a_il) {
				auto* v = VariantFor(a_il);
				if (v != a_il) {
					++g_swaps;
				}
				return v;
			}
		}
		return a_il;
	}

	// The layout bound on the immediate context, as last set through these hooks. CheckDraw uses it instead of asking
	// D3D on every draw, and now and then confirms it against IAGetInputLayout.
	ID3D11DeviceContext*            g_imm = nullptr;  // never dereferenced through this pointer: only compared
	std::atomic<ID3D11InputLayout*> g_immIL{ nullptr };
	std::atomic<bool>               g_immKnown{ false };
	bool                            g_ilTracked = false;  // the immediate context's IASetInputLayout is hooked

	inline void Bound(ID3D11DeviceContext* c, ID3D11InputLayout* il)
	{
		if (c == g_imm) {
			g_immIL.store(il, std::memory_order_relaxed);
			g_immKnown.store(true, std::memory_order_release);
		}
	}

	void STDMETHODCALLTYPE HkIASetIL0(ID3D11DeviceContext* c, ID3D11InputLayout* il)
	{
		auto* v = MaybeSwap(il);
		g_ilOrig0(c, v);
		Bound(c, v);
	}
	void STDMETHODCALLTYPE HkIASetIL1(ID3D11DeviceContext* c, ID3D11InputLayout* il)
	{
		auto* v = MaybeSwap(il);
		g_ilOrig1(c, v);
		Bound(c, v);
	}

	void HookIASetInputLayout(ID3D11Device* a_dev)
	{
		// the d3d11 function itself, not a context vtable slot: the immediate context's table is rewritten by d3d11
		std::vector<void*>   targets;
		ID3D11DeviceContext* ctx = nullptr;
		a_dev->GetImmediateContext(&ctx);
		const bool haveImmediate = ctx != nullptr;
		if (ctx) {
			targets.push_back((*reinterpret_cast<void***>(ctx))[17]);
			g_imm = ctx;  // lives as long as the device
			ctx->Release();
		}
		ID3D11DeviceContext* def = nullptr;
		if (SUCCEEDED(a_dev->CreateDeferredContext(0, &def)) && def) {
			targets.push_back((*reinterpret_cast<void***>(def))[17]);
			def->Release();
		}
		int slot = 0;
		for (std::size_t i = 0; i < targets.size() && slot < 2; ++i) {
			if (i > 0 && targets[i] == targets[0]) {
				continue;
			}
			void*      tramp = nullptr;
			const auto r1 = MH_CreateHook(targets[i], slot == 0 ? reinterpret_cast<void*>(&HkIASetIL0) : reinterpret_cast<void*>(&HkIASetIL1), &tramp);
			if (r1 == MH_OK) {
				(slot == 0 ? g_ilOrig0 : g_ilOrig1) = reinterpret_cast<IASetInputLayout_t>(tramp);
			}
			const auto r2 = r1 == MH_OK ? MH_EnableHook(targets[i]) : r1;
			logger::info("IASetInputLayout hook on {}: {}", ModuleOf(targets[i]), r2 == MH_OK ? "OK" : std::format("failed ({})", static_cast<int>(r2)));
			if (r2 == MH_OK) {
				g_ilTracked = g_ilTracked || (i == 0 && haveImmediate);
				++slot;
			}
		}
	}

	// ---- Vertex layout check at the first draw of each mesh (bFixVertexLayout) ------------------------------------------
	// BSGraphics::VertexDesc: bits 0-3 hold the vertex size / 4, the 4 bits at 4a+4 the byte offset / 4 of attribute a,
	// and the attribute flags start at bit 44.
	std::uint32_t VdSize(std::uint64_t a_vd) { return static_cast<std::uint32_t>(a_vd & 0xF) * 4; }
	std::uint32_t VdFlags(std::uint64_t a_vd) { return static_cast<std::uint32_t>((a_vd >> 44) & 0x7FF); }
	std::uint32_t VdOffset(std::uint64_t a_vd, int a_attr) { return static_cast<std::uint32_t>((a_vd >> (4 * a_attr + 2)) & 0x3C); }

	int AttributeOf(const char* a_sem, UINT a_index)
	{
		if (!a_sem || a_index != 0) {
			return -1;
		}
		if (_stricmp(a_sem, "POSITION") == 0) {
			return 0;
		}
		if (_stricmp(a_sem, "TEXCOORD") == 0) {
			return 1;
		}
		if (_stricmp(a_sem, "NORMAL") == 0) {
			return 3;
		}
		if (_stricmp(a_sem, "BINORMAL") == 0) {
			return 4;
		}
		if (_stricmp(a_sem, "COLOR") == 0) {
			return 5;
		}
		if (_stricmp(a_sem, "BLENDWEIGHT") == 0) {
			return 6;
		}
		return -1;
	}

	// Which elements of the layout read the vertex data somewhere else than the vertex format stores them. Empty: fits.
	std::string Misreads(const LayoutRec& a_rec, std::uint64_t a_vd)
	{
		std::string why;
		for (auto& el : a_rec.elements) {
			const int a = AttributeOf(el.SemanticName, el.SemanticIndex);
			if (el.InputSlot != 0 || a < 0) {
				continue;
			}
			if (!(VdFlags(a_vd) & (1u << a))) {
				why += std::format("reads {}{} at byte {} but the vertex data has none; ", el.SemanticName, el.SemanticIndex, el.AlignedByteOffset);
			} else if (el.AlignedByteOffset != VdOffset(a_vd, a)) {
				why += std::format("reads {}{} at byte {} but it is stored at byte {}; ", el.SemanticName, el.SemanticIndex, el.AlignedByteOffset, VdOffset(a_vd, a));
			}
		}
		return why;
	}

	bool SameElements(const LayoutRec& x, const LayoutRec& y)
	{
		if (x.elements.size() != y.elements.size()) {
			return false;
		}
		for (auto& a : x.elements) {
			bool found = false;
			for (auto& b : y.elements) {
				found = found || (_stricmp(a.SemanticName, b.SemanticName) == 0 && a.SemanticIndex == b.SemanticIndex && a.InputSlot == b.InputSlot);
			}
			if (!found) {
				return false;
			}
		}
		return true;
	}

	struct FixPlan
	{
		ID3D11InputLayout*                    existing = nullptr;  // an engine layout that already fits
		std::vector<std::string>              names;               // or the elements to build one from
		std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
		std::vector<std::uint8_t>             code;  // the bound shader's bytecode to build against
		std::string                           misread;
		std::string                           creator;  // what the engine was drawing when it made the bound layout
		std::uint64_t                         creatorEngineVd = 0;
		std::uint64_t                         creatorGeomVd = 0;
		bool                                  creatorKnown = false;
	};

	// False: the bound layout fits (or is unknown). Never guesses a format: offsets come from the vertex format, formats
	// from a layout the engine built true to that same format.
	bool PlanFix(ID3D11InputLayout* a_bad, ID3D11VertexShader* a_vs, std::uint64_t a_vd, FixPlan& a_plan)
	{
		std::scoped_lock l(g_recLock);
		auto             bad = g_layouts.find(a_bad);
		if (bad == g_layouts.end()) {
			return false;
		}
		a_plan.misread = Misreads(bad->second, a_vd);
		if (a_plan.misread.empty()) {
			return false;
		}
		a_plan.creator = bad->second.creator;
		a_plan.creatorEngineVd = bad->second.engineVd;
		a_plan.creatorGeomVd = bad->second.geomVd;
		a_plan.creatorKnown = bad->second.geomKnown;
		auto               vs = g_vs.find(a_vs);
		const std::string& want = vs != g_vs.end() ? vs->second.sig : bad->second.sig;
		for (auto& [il, rec] : g_layouts) {
			if (il != a_bad && TrueTo(rec, a_vd) && rec.sig == want && SameElements(rec, bad->second)) {
				a_plan.existing = il;
				return true;
			}
		}
		if (vs == g_vs.end() || vs->second.code.size() < 32) {
			return true;  // nothing to build against: reported as not fixed
		}
		for (auto& el : bad->second.elements) {
			const int a = AttributeOf(el.SemanticName, el.SemanticIndex);
			if (el.InputSlot != 0 || a < 0 || !(VdFlags(a_vd) & (1u << a))) {
				a_plan.names.clear();
				a_plan.elements.clear();
				return true;  // something this vertex data cannot supply: leave it alone
			}
			D3D11_INPUT_ELEMENT_DESC ne = el;
			ne.AlignedByteOffset = VdOffset(a_vd, a);
			bool haveFormat = false;
			for (auto& [il, rec] : g_layouts) {
				if (!TrueTo(rec, a_vd)) {
					continue;
				}
				for (auto& le : rec.elements) {
					if (le.InputSlot == 0 && _stricmp(le.SemanticName, el.SemanticName) == 0 && le.SemanticIndex == el.SemanticIndex && le.AlignedByteOffset == ne.AlignedByteOffset) {
						ne.Format = le.Format;
						haveFormat = true;
						break;
					}
				}
				if (haveFormat) {
					break;
				}
			}
			if (!haveFormat) {
				a_plan.names.clear();
				a_plan.elements.clear();
				return true;
			}
			a_plan.names.emplace_back(el.SemanticName);
			a_plan.elements.push_back(ne);
		}
		a_plan.code = vs->second.code;
		return true;
	}

	std::atomic<std::uint64_t>        g_vtxFixed{ 0 }, g_vtxUnfixed{ 0 }, g_vtxFixedDraws{ 0 };
	std::unordered_set<ID3D11InputLayout*> g_built;  // layouts this plugin assembled, under g_vtxSeenLock
	std::atomic<bool>                 g_vtxNotified{ false };
	std::mutex                        g_vtxSeenLock;
	std::unordered_set<std::uint64_t> g_vtxSeen;  // combinations already counted and reported, under g_vtxSeenLock

	// ---- Cost of the check (bPerfLog=1): time spent per section, logged every 5 s -------------------------------
	bool                       g_perf = false;
	std::atomic<std::uint64_t> g_pDraws{ 0 }, g_pChecked{ 0 }, g_pFast{ 0 }, g_pTotal{ 0 }, g_pGet{ 0 }, g_pVb{ 0 }, g_pLook{ 0 }, g_pSwapped{ 0 };
	inline std::uint64_t       Tsc() { return g_perf ? __rdtsc() : 0; }

	struct Verdict
	{
		ID3D11InputLayout* sub = nullptr;  // draw with this instead, or nullptr: draw as is
		bool               fits = false;   // the layout reads this vertex format correctly, whatever the shader
	};

	// Returns the layout to draw with instead of the bound one, or nullptr to draw as is. a_fits: see Verdict.
	ID3D11InputLayout* CheckVertexLayout(ID3D11DeviceContext* c, ID3D11InputLayout* a_il, ID3D11VertexShader* a_vs, std::uint64_t vd, bool& a_fits)
	{
		a_fits = false;
		const auto                                              t0 = Tsc();
		thread_local std::unordered_map<std::uint64_t, Verdict> verdict;
		thread_local std::uint32_t                              epoch = 0;
		const auto                                              now = g_epoch.load(std::memory_order_relaxed);
		if (epoch != now || verdict.size() > 100000) {
			verdict.clear();
			epoch = now;
		}
		const std::uint64_t key = (reinterpret_cast<std::uintptr_t>(a_il) * 0x9E3779B97F4A7C15ull) ^ (vd * 0xC2B2AE3D27D4EB4Full) ^
		                          (reinterpret_cast<std::uintptr_t>(a_vs) * 0x165667B19E3779F9ull);
		const auto it = verdict.find(key);
		const auto t1 = Tsc();
		if (g_perf) {
			g_pLook.fetch_add(t1 - t0, std::memory_order_relaxed);
		}
		if (it != verdict.end() && it->second.fits) {
			a_fits = true;  // the vertex data's stride cannot change that
			return nullptr;
		}
		// Only now the vertex buffer: whether to act at all depends on it.
		ID3D11Buffer* vb = nullptr;
		UINT          stride = 0, offset = 0;
		c->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
		if (vb) {
			vb->Release();
		}
		if (g_perf) {
			g_pVb.fetch_add(__rdtsc() - t1, std::memory_order_relaxed);
		}
		if (!VdSize(vd) || stride != VdSize(vd)) {
			return nullptr;  // particles and other generated geometry carry their own vertex data and layout
		}
		if (it != verdict.end()) {
			if (it->second.sub) {
				g_vtxFixedDraws.fetch_add(1, std::memory_order_relaxed);
			}
			return it->second.sub;
		}
		FixPlan plan;
		if (!PlanFix(a_il, a_vs, vd, plan)) {
			verdict[key] = { nullptr, true };  // fits (or not a layout we know)
			a_fits = true;
			return nullptr;
		}
		ID3D11InputLayout* sub = plan.existing;
		bool               built = false;
		if (!sub && !plan.elements.empty() && g_device) {
			for (std::size_t i = 0; i < plan.elements.size(); ++i) {
				plan.elements[i].SemanticName = plan.names[i].c_str();
			}
			// outside every lock: the creation hook records the new layout
			const auto hr = g_device->CreateInputLayout(plan.elements.data(), static_cast<UINT>(plan.elements.size()), plan.code.data(), plan.code.size(), &sub);
			built = SUCCEEDED(hr) && sub;
			if (!built) {
				sub = nullptr;
			}
			if (LogOn(spdlog::level::debug)) {
				logger::debug("    built layout {} for this vertex format and shader: {}(hr=0x{:08X})", static_cast<const void*>(sub),
					Describe(plan.elements.data(), static_cast<UINT>(plan.elements.size()), true), static_cast<std::uint32_t>(hr));
			}
		}
		verdict[key] = { sub, false };
		if (sub) {
			g_vtxFixedDraws.fetch_add(1, std::memory_order_relaxed);
		}
		bool first = false;
		bool reused = false;  // a layout this plugin assembled earlier for the same format
		{
			std::scoped_lock l(g_vtxSeenLock);
			first = g_vtxSeen.insert(key).second;
			if (built) {
				g_built.insert(sub);
			} else if (sub) {
				reused = g_built.contains(sub);
			}
		}
		if (first) {
			(sub ? g_vtxFixed : g_vtxUnfixed).fetch_add(1, std::memory_order_relaxed);
			char mesh[768];
			DescribeGeometryRaw(t_geometry, mesh, sizeof(mesh));
			logger::warn("Vertex layout mix-up {}: {} [{} shader] vertexDesc {}", sub ? "FIXED" : "NOT fixed", mesh, t_shader ? t_shader : "?", Hex(vd));
			logger::warn("    the bound layout {} {}", static_cast<const void*>(a_il), plan.misread);
			if (sub) {
				logger::warn("    drawn with layout {} instead ({})", static_cast<const void*>(sub),
					built ? "assembled from this vertex format for the shader in use" : reused ? "assembled earlier for this vertex format" : "the engine's own layout for this vertex format");
			} else {
				logger::warn("    not fixed: no layout true to this vertex format is known yet for this shader");
			}
			if (LogOn(spdlog::level::debug)) {
				logger::debug("    the bound layout was built while drawing {} (engine vertexDesc {}, that geometry's vertexDesc {})", plan.creator,
					Hex(plan.creatorEngineVd), plan.creatorKnown ? Hex(plan.creatorGeomVd) : std::string("?"));
			}
		}
		if (sub && !g_vtxNotified.exchange(true)) {
			Notify("InputLayoutGuard: fixed a vertex layout mix-up (garbled effects) - see InputLayoutGuard.log");
		}
		return sub;
	}

	thread_local ID3D11InputLayout* t_sub = nullptr;  // set by CheckDraw for the coming draw only

	// Layouts known to read a vertex format correctly, per thread. That depends only on the layout and the format, so a hit
	// needs no D3D query at all. Exact compare: a slot holds one pair, a collision only evicts.
	struct FitSlot
	{
		ID3D11InputLayout* il = nullptr;
		std::uint64_t      vd = 0;
		std::uint32_t      epoch = 0;
	};
	thread_local FitSlot t_fits[256];

	inline FitSlot& FitFor(ID3D11InputLayout* il, std::uint64_t vd)
	{
		return t_fits[((reinterpret_cast<std::uintptr_t>(il) ^ vd) * 0x9E3779B97F4A7C15ull) >> 56];
	}

	std::atomic<bool> g_trackOff{ false };  // the tracked layout once disagreed with D3D: always ask D3D from then on

	// Checks the pass set up last, at its first draw; t_sub gets the layout to draw with, if the bound one misreads.
	inline void CheckDraw(ID3D11DeviceContext* c)
	{
		t_sub = nullptr;
		if (!t_fresh) {
			return;
		}
		t_fresh = false;
		std::uint64_t vd = 0;
		if (!t_geometry || !ReadVertexDesc(t_geometry, vd) || vd == 0) {
			return;
		}
		const auto epoch = g_layoutEpoch.load(std::memory_order_relaxed);
		if (c == g_imm && g_ilTracked && g_immKnown.load(std::memory_order_acquire) && !g_trackOff.load(std::memory_order_relaxed)) {
			auto*                      il = g_immIL.load(std::memory_order_relaxed);
			thread_local std::uint32_t n = 0;
			if ((++n & 63) == 0) {  // now and then, confirm the tracked layout against D3D
				ID3D11InputLayout* cur = nullptr;
				c->IAGetInputLayout(&cur);
				if (cur) {
					cur->Release();
				}
				if (cur != il) {
					if (cur && !g_trackOff.exchange(true)) {
						logger::warn("the bound layout changed without IASetInputLayout ({} -> {}): checking every draw through D3D from now on",
							static_cast<const void*>(il), static_cast<const void*>(cur));
					}
					il = cur;
				}
			}
			if (!il) {
				return;  // nothing bound: nothing to misread
			}
			if (const auto& f = FitFor(il, vd); f.il == il && f.vd == vd && f.epoch == epoch) {
				if (g_perf) {
					g_pFast.fetch_add(1, std::memory_order_relaxed);
				}
				return;
			}
		}
		const auto         t0 = Tsc();
		ID3D11InputLayout* il = nullptr;
		c->IAGetInputLayout(&il);
		if (il) {
			il->Release();  // only the addresses are used
		}
		if (!il) {
			return;
		}
		if (const auto& f = FitFor(il, vd); f.il == il && f.vd == vd && f.epoch == epoch) {
			if (g_perf) {
				g_pFast.fetch_add(1, std::memory_order_relaxed);
			}
			return;
		}
		ID3D11VertexShader* vs = nullptr;
		c->VSGetShader(&vs, nullptr, nullptr);
		if (vs) {
			vs->Release();
		}
		if (g_perf) {
			g_pGet.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
			g_pChecked.fetch_add(1, std::memory_order_relaxed);
		}
		if (!vs) {
			return;
		}
		bool fits = false;
		t_sub = CheckVertexLayout(c, il, vs, vd, fits);
		if (fits) {
			FitFor(il, vd) = { il, vd, epoch };
		}
	}

	using DrawIndexed_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
	using Draw_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
	using DrawIndexedInstanced_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
	using DrawInstanced_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
	DrawIndexed_t          g_origDI = nullptr;
	Draw_t                 g_origD = nullptr;
	DrawIndexedInstanced_t g_origDII = nullptr;
	DrawInstanced_t        g_origDInst = nullptr;

	// Swaps the layout for this one draw, then puts back what the engine believes is bound.
	template <class F>
	void DrawWith(ID3D11DeviceContext* c, F&& a_draw)
	{
		const auto t0 = Tsc();
		CheckDraw(c);
		auto* sub = t_sub;
		if (g_perf) {
			g_pTotal.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
			g_pDraws.fetch_add(1, std::memory_order_relaxed);
			if (sub) {
				g_pSwapped.fetch_add(1, std::memory_order_relaxed);
			}
		}
		if (!sub) {
			a_draw();
			return;
		}
		ID3D11InputLayout* cur = nullptr;
		c->IAGetInputLayout(&cur);
		c->IASetInputLayout(sub);
		a_draw();
		c->IASetInputLayout(cur);
		if (cur) {
			cur->Release();
		}
	}

	void STDMETHODCALLTYPE HkDrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d)
	{
		DrawWith(c, [&] { g_origDI(c, a, b, d); });
	}
	void STDMETHODCALLTYPE HkDraw(ID3D11DeviceContext* c, UINT a, UINT b)
	{
		DrawWith(c, [&] { g_origD(c, a, b); });
	}
	void STDMETHODCALLTYPE HkDrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f)
	{
		DrawWith(c, [&] { g_origDII(c, a, b, d, e, f); });
	}
	void STDMETHODCALLTYPE HkDrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e)
	{
		DrawWith(c, [&] { g_origDInst(c, a, b, d, e); });
	}

	template <class T>
	bool Detour(void* a_target, void* a_hook, T& a_orig, const char* a_name)
	{
		void*      tramp = nullptr;
		const auto r1 = MH_CreateHook(a_target, a_hook, &tramp);
		if (r1 == MH_OK) {
			a_orig = reinterpret_cast<T>(tramp);  // set before enabling: the hook may fire at once
		}
		const auto r2 = r1 == MH_OK ? MH_EnableHook(a_target) : r1;
		if (r2 != MH_OK) {
			logger::warn("{} hook failed ({}) on {}", a_name, static_cast<int>(r2), ModuleOf(a_target));
		} else {
			logger::debug("{} hook on {}: OK", a_name, ModuleOf(a_target));
		}
		return r2 == MH_OK;
	}

	bool HookVertexLayoutFix(ID3D11Device* a_dev)
	{
		bool                 ok = Detour((*reinterpret_cast<void***>(a_dev))[12], reinterpret_cast<void*>(&HkCreateVS), g_origCreateVS, "CreateVertexShader");
		ID3D11DeviceContext* ctx = nullptr;
		a_dev->GetImmediateContext(&ctx);
		if (!ctx) {
			return false;
		}
		auto** vt = *reinterpret_cast<void***>(ctx);
		ok = Detour(vt[12], reinterpret_cast<void*>(&HkDrawIndexed), g_origDI, "DrawIndexed") && ok;
		ok = Detour(vt[13], reinterpret_cast<void*>(&HkDraw), g_origD, "Draw") && ok;
		ok = Detour(vt[20], reinterpret_cast<void*>(&HkDrawIndexedInstanced), g_origDII, "DrawIndexedInstanced") && ok;
		ok = Detour(vt[21], reinterpret_cast<void*>(&HkDrawInstanced), g_origDInst, "DrawInstanced") && ok;
		ctx->Release();
		return ok;
	}

	// Every 5 s: draws seen, passes checked, and the time the check took, total and per section.
	void StartPerfLog()
	{
		std::thread([] {
			LARGE_INTEGER f{}, q0{}, q1{};
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&q0);
			const auto c0 = __rdtsc();
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
			QueryPerformanceCounter(&q1);
			const auto   c1 = __rdtsc();
			const double ns = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1e9 / static_cast<double>(f.QuadPart);
			const double tscPerNs = static_cast<double>(c1 - c0) / ns;
			logger::info("[perf] timer: {:.3f} TSC ticks per ns", tscPerNs);
			for (;;) {
				std::this_thread::sleep_for(std::chrono::seconds(5));
				const double draws = static_cast<double>(g_pDraws.exchange(0));
				const double checked = static_cast<double>(g_pChecked.exchange(0));
				const double fast = static_cast<double>(g_pFast.exchange(0));
				const double total = static_cast<double>(g_pTotal.exchange(0)) / tscPerNs;  // ns
				const double get = static_cast<double>(g_pGet.exchange(0)) / tscPerNs;
				const double vb = static_cast<double>(g_pVb.exchange(0)) / tscPerNs;
				const double look = static_cast<double>(g_pLook.exchange(0)) / tscPerNs;
				const auto   swapped = g_pSwapped.exchange(0);
				if (draws == 0) {
					continue;
				}
				logger::info("[perf] 5 s: {:.0f} draws/s, {:.0f} checked/s, {:.0f} known to fit/s | check cost {:.2f} ms per second ({:.0f} ns per draw) | "
							  "sections per checked draw: layout+shader query {:.0f} ns, vertex buffer {:.0f} ns, lookup {:.0f} ns | swapped draws {}",
					draws / 5, checked / 5, fast / 5, total / 5e6, total / draws, checked ? get / checked : 0.0, checked ? vb / checked : 0.0,
					checked ? look / checked : 0.0, swapped);
			}
		}).detach();
	}

	// ---- Install -----------------------------------------------------------------------------------------------------------
	bool g_installed = false;

	void TryInstall(const char* a_when)
	{
		if (g_installed) {
			return;
		}
		auto* dev = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
		if (!dev) {
			logger::info("{}: renderer device not created yet", a_when);
			return;
		}
		g_installed = true;
		if (MH_Initialize() != MH_OK) {
			logger::error("MinHook init failed; guard disabled");
			return;
		}
		void* target = (*reinterpret_cast<void***>(dev))[11];  // ID3D11Device::CreateInputLayout
		void* tramp = nullptr;
		const auto r1 = MH_CreateHook(target, reinterpret_cast<void*>(&HkCreateInputLayout), &tramp);
		if (r1 == MH_OK) {
			g_orig = reinterpret_cast<CreateInputLayout_t>(tramp);  // set before enabling: the hook may fire at once
		}
		const auto r2 = r1 == MH_OK ? MH_EnableHook(target) : r1;
		if (r2 != MH_OK) {
			logger::error("CreateInputLayout hook failed ({}) on {}", static_cast<int>(r2), ModuleOf(target));
			return;
		}
		g_device = dev;
		HookIASetInputLayout(dev);

		// mesh attribution: remember the geometry each shader sets up before it draws
		HookSetupGeometry<0>(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSLightingShader[0] }.address(), "Lighting");
		HookSetupGeometry<1>(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSEffectShader[0] }.address(), "Effect");
		HookSetupGeometry<2>(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSUtilityShader[0] }.address(), "Utility");

		const char* fix = "off";
		if (g_cfg.fixVertexLayout) {
			g_perf = g_cfg.perfLog;  // before the draw hooks: a draw must never see it change mid-way
			fix = HookVertexLayoutFix(dev) ? "on" : "FAILED";
			if (g_perf) {
				StartPerfLog();
			}
		}
		logger::info("{}: guard installed on CreateInputLayout ({}); repair={} consoleNotify={} fixVertexLayout={} logLevel={}", a_when, ModuleOf(target), g_cfg.repair,
			g_cfg.consoleNotify, fix, g_cfg.logLevel);
	}

	void LoadConfig()
	{
		const auto path = std::filesystem::current_path() / "Data/SKSE/Plugins/InputLayoutGuard.ini";
		const auto p = path.wstring();
		g_cfg.repair = GetPrivateProfileIntW(L"General", L"bRepair", 1, p.c_str()) != 0;
		g_cfg.consoleNotify = GetPrivateProfileIntW(L"General", L"bConsoleNotify", 1, p.c_str()) != 0;
		g_cfg.fixVertexLayout = GetPrivateProfileIntW(L"General", L"bFixVertexLayout", 1, p.c_str()) != 0;
		g_cfg.logLevel = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"General", L"iLogLevel", 0, p.c_str())), 0, 2);
		g_cfg.perfLog = GetPrivateProfileIntW(L"General", L"bPerfLog", 0, p.c_str()) != 0;
	}

	void InitializeLog()
	{
		auto path = logger::log_directory();
		if (!path) {
			stl::report_and_fail("no log directory"sv);
		}
		*path /= "InputLayoutGuard.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
		auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
		spdlog::set_pattern("[%H:%M:%S.%e] [%l] %v"s);
	}

	void ApplyLogLevel()
	{
		static constexpr spdlog::level::level_enum kLevels[] = { spdlog::level::info, spdlog::level::debug, spdlog::level::trace };
		if (auto* log = spdlog::default_logger_raw()) {
			log->set_level(kLevels[g_cfg.logLevel]);
			log->flush_on(kLevels[g_cfg.logLevel]);
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	InitializeLog();
	SKSE::Init(a_skse, false);
	LoadConfig();
	ApplyLogLevel();
	logger::info("Input Layout Guard {} loaded ({})", SKSE::PluginDeclaration::GetSingleton()->GetVersion().string(), REL::Module::get().version().string());
	SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* m) {
		switch (m->type) {
		case SKSE::MessagingInterface::kPostLoad:
			TryInstall("PostLoad");
			break;
		case SKSE::MessagingInterface::kPostPostLoad:
			TryInstall("PostPostLoad");
			break;
		case SKSE::MessagingInterface::kInputLoaded:
			TryInstall("InputLoaded");
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			TryInstall("DataLoaded");
			break;
		case SKSE::MessagingInterface::kPostLoadGame:
			logger::info("game loaded: {} layout failure(s) seen, {} repaired, {} per-shader swaps so far | vertex layout mix-ups: {} fixed, {} not fixed, {} draws fixed",
				g_failures.load(), g_repaired.load(), g_swaps.load(), g_vtxFixed.load(), g_vtxUnfixed.load(), g_vtxFixedDraws.load());
			break;
		default:
			break;
		}
	});
	return true;
}
