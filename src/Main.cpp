#include "obse/PluginAPI.h"
#include "obse/CommandTable.h"
#include "obse/GameAPI.h"
#include "obse/GameObjects.h"
#include "obse/GameData.h"
#include "obse/GameForms.h"
#include "obse/GameExtraData.h"
#include "obse/GameBSExtraData.h"
#include "obse/GameActorValues.h"
#include "obse/GameOSDepend.h"
#include "obse/GameRTTI.h"
#include "obse/Script.h"
#include "obse/Utilities.h"

#include <windows.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <utility>
#include <share.h>
#include <intrin.h>

// ============================================================
//  BBS - Blockhead Body/Head Suffix
//  Fork of Blockhead EquipSuffix v0.6.0
//
//  State-driven suffix overrides for equipment AND the
//  actor's own body/head mesh + texture assets, a health-gated
//  mesh/texture line, and a break-equipment system.
// ============================================================

static constexpr UInt32 kEquipHookAddress  = 0x00469230;   // Blockhead equipment hook (TESBipedModelFormGetBodyPartModel)
static constexpr UInt32 kBodyTexHookAddr   = 0x0052D4C9;   // Blockhead body texture hook
static constexpr UInt32 kBodyModelAHook    = 0x0047ABFA;   // Blockhead body model hook A
static constexpr UInt32 kBodyModelBHook    = 0x00523934;   // Blockhead body model hook B
static constexpr UInt32 kBodyEGTHookAddr   = 0x0052D612;   // Blockhead body EGT hook
static constexpr UInt32 kBodyModelGetFn    = 0x0052BE80;   // TESRace::GetPartModel(SEX, BIPED_OBJECT)
static constexpr UInt32 kHeadFaceGenFn     = 0x0052CD50;   // TESRace::GetFaceGenData (retn 8)
static constexpr UInt32 kTESModelCtor      = 0x0046D7E0;   // TESModel::TESModel
static constexpr UInt32 kTESModelDtor      = 0x0046D850;   // TESModel::~TESModel
static constexpr UInt32 kTESTextureCtor    = 0x0046FFD0;   // TESTexture::TESTexture
static constexpr UInt32 kTESTextureDtor    = 0x00470040;   // TESTexture::~TESTexture

// ------------------------------------------------------------
//  Game data structures (mirrors Blockhead's layouts)
// ------------------------------------------------------------

struct BodyPartData
{
	TESForm*	modelSource;
	TESModel*	model;
	NiNode*		model3D;
	UInt32		unk0C;
};

struct ActorBodyModelData
{
	enum { kBodyPart__MAX = 16 };

	NiNode*			bip01Node;
	UInt8			pad[0x4C - 0x004];
	BodyPartData	bodyParts[kBodyPart__MAX];
	UInt32			unk14C;
	TESObjectREFR*	parentRef;
};
STATIC_ASSERT(sizeof(BodyPartData) == 0x10);
STATIC_ASSERT(offsetof(ActorBodyModelData, bodyParts) == 0x4C);
STATIC_ASSERT(offsetof(ActorBodyModelData, parentRef) == 0x150);

// FaceGenHeadParameters - the struct the game fills in at 0x52CD50
// (TESRace::GetFaceGenData(TESNPC*, FaceGenHeadParameters&), retn 8).
// Layout cross-checked against Blockhead's BlockheadInternals.h and the
// tes4decomp-public PDB dump. The component arrays are Gamebryo NiTArray,
// NOT a raw T**/count pair: the object starts with its vtable pointer.
struct FaceGenPointerArray
{
	void*	vtable;				// 00
	void**	data;				// 04
	UInt16	capacity;			// 08  allocated slots
	UInt16	firstFreeEntry;		// 0A  next insertion index == used count
	UInt16	numObjs;			// 0C  non-null entries
	UInt16	growSize;			// 0E
};

struct FaceGenHeadParameters
{
	enum
	{
		kFaceGenData_Head = 0,
		kFaceGenData_EarsMale,
		kFaceGenData_EarsFemale,
		kFaceGenData_Mouth,
		kFaceGenData_TeethLower,
		kFaceGenData_TeethUpper,
		kFaceGenData_Tongue,
		kFaceGenData_EyesLeft,
		kFaceGenData_EyesRight = 8,
		kFaceGenData__END = 9,
	};

	UInt8				pad00[0x74];		// 00  FaceGenData + hair/eyes/sex
	FaceGenPointerArray	models;				// 74  TESModel*
	FaceGenPointerArray	textures;			// 84  TESTexture*
	FaceGenPointerArray	nodeNames;			// 94  const char*
	FaceGenPointerArray	sourceTextures;		// A4  NiPointer<NiTexture>
	UInt8				useFaceGenTexturing;	// B4
	UInt8				padB5[3];			// B5
	TESModel*			eyeLeft;			// B8  used instead of models[7]
	TESModel*			eyeRight;			// BC  used instead of models[8]
	SInt32				unkC0;				// C0  init to -1
};
STATIC_ASSERT(sizeof(TESModel) == 0x18);
STATIC_ASSERT(offsetof(TESModel, nifPath) == 0x04);
STATIC_ASSERT(sizeof(FaceGenPointerArray) == 0x10);
STATIC_ASSERT(offsetof(FaceGenHeadParameters, models) == 0x74);
STATIC_ASSERT(offsetof(FaceGenHeadParameters, textures) == 0x84);
STATIC_ASSERT(offsetof(FaceGenHeadParameters, eyeLeft) == 0xB8);
STATIC_ASSERT(offsetof(FaceGenHeadParameters, eyeRight) == 0xBC);
STATIC_ASSERT(sizeof(FaceGenHeadParameters) == 0xC4);

static const char* kHeadComponentNames[] = { "Head","EarsMale","EarsFemale","Mouth","TeethLower","TeethUpper","Tongue","EyesLeft","EyesRight" };

// ------------------------------------------------------------
//  Code patching primitives
// ------------------------------------------------------------

static UInt32 GetModuleImageSize(HMODULE module)
{
	const UInt8* base = (const UInt8*)module;
	const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
	const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
	return nt->OptionalHeader.SizeOfImage;
}

static bool IsAddressInModule(UInt32 address, HMODULE module)
{
	UInt32 base = (UInt32)module;
	UInt32 size = GetModuleImageSize(module);
	if (!base || !size) return false;
	return address >= base && address < base + size;
}

// Validate a pointer discovered from a jump/call before calling it.
static bool IsExecutableAddress(UInt32 address)
{
	MEMORY_BASIC_INFORMATION mbi = {};
	if (!VirtualQuery((const void*)address, &mbi, sizeof(mbi))) return false;
	if (mbi.State != MEM_COMMIT) return false;
	DWORD protect = mbi.Protect & 0xFF;
	return protect == PAGE_EXECUTE || protect == PAGE_EXECUTE_READ ||
		protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
}

static bool WriteJump(UInt32 addr, void* target)
{
	if (!IsExecutableAddress(addr)) return false;
	UInt32 rel = (UInt32)target - addr - 5;
	BYTE code[5] = { 0xE9, (BYTE)rel, (BYTE)(rel >> 8), (BYTE)(rel >> 16), (BYTE)(rel >> 24) };
	DWORD old;
	if (!VirtualProtect((void*)addr, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
	memcpy((void*)addr, code, 5);
	if (!VirtualProtect((void*)addr, 5, old, &old)) return false;
	FlushInstructionCache(GetCurrentProcess(), (void*)addr, 5);
	return true;
}

static void* ReadJumpTarget(UInt32 addr)
{
	if (!IsExecutableAddress(addr)) return nullptr;
	__try
	{
		BYTE* code = (BYTE*)addr;
		if (code[0] != 0xE9) return nullptr;
		UInt32 rel = *(UInt32*)(code + 1);
		return (void*)(addr + 5 + rel);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return nullptr;
	}
}

// Scan a stub for the first relative call (E8) and return its target.
static void* FindCallTargetInStub(const void* stub, int maxBytes)
{
	if (!stub || !IsExecutableAddress((UInt32)stub)) return nullptr;
	__try
	{
		const BYTE* p = (const BYTE*)stub;
		for (int i = 0; i < maxBytes - 5; i++)
		{
			if (p[i] == 0xE8)
			{
				UInt32 rel = *(const UInt32*)(p + i + 1);
				return (void*)((UInt32)stub + i + 5 + rel);
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return nullptr;
	}
	return nullptr;
}

// Build a trampoline: copy `copyLen` bytes from `addr` into executable memory,
// then jump back to addr+copyLen. Returns the trampoline pointer.
static void* BuildTrampoline(UInt32 addr, UInt32 copyLen)
{
	void* tramp = VirtualAlloc(nullptr, copyLen + 5, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!tramp) return nullptr;
	memcpy(tramp, (const void*)addr, copyLen);
	BYTE* code = (BYTE*)tramp + copyLen;
	UInt32 rel = ((UInt32)addr + copyLen) - ((UInt32)tramp + copyLen) - 5;
	code[0] = 0xE9;
	*(UInt32*)(code + 1) = rel;
	if (!FlushInstructionCache(GetCurrentProcess(), tramp, copyLen + 5))
	{
		VirtualFree(tramp, 0, MEM_RELEASE);
		return nullptr;
	}
	return tramp;
}

// Patch `addr` with a jump to `target`, NOP-padding up to `copyLen` bytes.
static bool PatchJumpN(UInt32 addr, void* target, UInt32 copyLen)
{
	if (copyLen < 5 || copyLen > 16 || !IsExecutableAddress(addr)) return false;
	UInt32 rel = (UInt32)target - addr - 5;
	BYTE code[16] = { 0 };
	code[0] = 0xE9;
	*(UInt32*)(code + 1) = rel;
	for (UInt32 i = 5; i < copyLen; i++)
		code[i] = 0x90;
	DWORD old;
	if (!VirtualProtect((void*)addr, copyLen, PAGE_EXECUTE_READWRITE, &old)) return false;
	memcpy((void*)addr, code, copyLen);
	if (!VirtualProtect((void*)addr, copyLen, old, &old)) return false;
	FlushInstructionCache(GetCurrentProcess(), (void*)addr, copyLen);
	return true;
}

// ------------------------------------------------------------
//  Forward declarations
// ------------------------------------------------------------

static void __cdecl  BBSBodyTextureHandler(TESRace* Race, UInt8 BodyPart, TESNPC* NPC, BSStringT* OutTexPath, const char* Format, const char* OrgTexPath);
static TESModel* __stdcall BBSBodyModelHandler(TESNPC* NPC, TESRace* Race, UInt32 Gender, UInt32 BodyPart);
static TESModel* __stdcall BBSBodyEGTHandler(TESNPC* NPC, UInt32 BodyPart, TESModel* Original);
static void __stdcall DoHeadFaceGen(TESRace* Race, TESNPC* NPC, FaceGenHeadParameters* Params);

// Set by the body-model-A hook from the caller's frame (TESNPC::InitParts' apRef).
// Read by body/head handlers, validated against the NPC before use.
static TESObjectREFR* g_bodyActorRef = nullptr;

// Hook-A context flag: set only around the body-model-A handler call. Used to
// remember NPC -> actor ref for queued facegen head builds, which can run after
// the shared g_bodyActorRef has been overwritten by another actor's InitNaked.
static int g_bodyModelAHookActive = 0;
static void* g_bodyBipedAnim = nullptr;   // InitParts arg2 (BipedAnim*), from the hook-A frame
static std::unordered_map<TESNPC*, TESObjectREFR*> g_actorRefByNPC;
static SRWLOCK g_actorRefByNPCLock = SRWLOCK_INIT;

// Active Lovers participants observed during any per-actor lovers: clause eval.
// Keyed by refID so each dynamic tick can re-resolve safely via LookupFormByID.
// (The installed Lovers 1.4 main flow uses xLoversPkrQuest.arPairs and leaves
// xLoversQuest.Offence/Deffence at zero; the marker items are still authoritative.)
static std::unordered_set<UInt32> g_loversSeenRefs;

// Set only while DynamicRefreshActor calls ReplaceRefModel; body handler logs
// its decisions in that window so we can see whether InitNaked reached it.
static bool g_dynRebuildActive = false;

__declspec(naked) void BodyTextureHook()
{
	__asm
	{
		push	[ebp - 0x20]
		push	[ebp - 0x1C]
		push	edi
		call	BBSBodyTextureHandler
		add		esp, 0xC
		mov		edx, 0x0052D4CE
		jmp		edx
	}
}

__declspec(naked) void BodyModelAHook()
{
	__asm
	{
		// At this point the caller is TESNPC::InitParts(apRef, apBipedAnim);
		// apRef is the first argument at [esp + 0x40]. Stash it so body/head
		// handlers can evaluate per-actor clauses (dead/alive, location, ...).
		mov		eax, [esp + 0x14]
		mov		edx, [esp + 0x40]
		mov		dword ptr [g_bodyActorRef], edx
		mov		edx, [esp + 0x44]
		mov		dword ptr [g_bodyBipedAnim], edx
		mov		dword ptr [g_bodyModelAHookActive], 1
		push	ecx
		push	eax
		call	BBSBodyModelHandler
		mov		dword ptr [g_bodyModelAHookActive], 0
		mov		edx, 0x0047ABFF
		jmp		edx
	}
}

__declspec(naked) void BodyModelBHook()
{
	__asm
	{
		push	ecx
		push	edi
		call	BBSBodyModelHandler
		mov		edx, 0x00523939
		jmp		edx
	}
}

__declspec(naked) void BodyEGTHook()
{
	__asm
	{
		add		esp, 0xC
		mov		eax, [esp + 0x8]
		push	esi
		push	ebp
		push	eax
		call	BBSBodyEGTHandler
		mov		esi, eax
		cmp		esi, 0
		mov		edx, 0x0052D617
		jmp		edx
	}
}

__declspec(naked) void HeadFaceGenHook()
{
	__asm
	{
		push	ebp
		mov		ebp, esp
		pushad
		push	[ebp + 0xC]
		push	[ebp + 0x8]
		push	ecx
		call	DoHeadFaceGen
		popad
		pop		ebp
		retn	8
	}
}

static PluginHandle g_pluginHandle = 0;

// Blockhead's equipment handler (chained).
static void* g_BlockheadEquipInner = nullptr;

// Blockhead's body/head asset handlers (chained).
static void* g_BlockheadTexInner  = nullptr;
static void* g_BlockheadModelInner = nullptr;
static void* g_BlockheadEGTInner  = nullptr;

// Entry-detour trampolines.
static void* g_HeadFaceGenTrampoline = nullptr;

// ============================================================
//  EquipSuffix namespace - rule engine + overrides
// ============================================================

namespace EquipSuffix
{
		static std::unordered_map<std::string, int>					s_RaceGroups;
		static std::unordered_map<std::string, std::vector<UInt32>>	s_NPCGroups;
		static std::unordered_map<UInt32, std::vector<UInt32>>		s_InvisibleNPCs;
		static std::unordered_map<std::string, TESModel*>			s_ModelCache;

		// ---- rule engine ----

		struct RuleClause
		{
			enum Type { kType_NPC, kType_Race, kType_RaceGroup, kType_Faction, kType_Class,
						kType_InvCount, kType_Worldspace, kType_Cell, kType_QuestStage, kType_Weather,
						kType_GMST, kType_QuestVar, kType_Lovers, kType_Dead };
			enum Op { kOp_EQ, kOp_NE, kOp_LT, kOp_LE, kOp_GT, kOp_GE };
			enum LoversKind { kLovers_Scene, kLovers_Role, kLovers_Pos, kLovers_Stage, kLovers_Group };
			enum LoversRole { kLoversRole_Off = 1, kLoversRole_Def = 2 };

			Type		type;
			UInt32		formID;
			std::string	strParam;
			Op			op;
			SInt32		num;
			double		fnum;      // gst: float comparison value
			UInt32		varIndex;
			bool		byName;
			UInt8		loversKind; // kLovers_*
			UInt8		loversRole; // kLoversRole_*

			RuleClause() : type(kType_NPC), formID(0), op(kOp_EQ), num(0), fnum(0.0), varIndex(0), byName(false),
				loversKind(kLovers_Scene), loversRole(0) {}
		};

		struct EquipRule
		{
			std::string					suffix;
			std::vector<RuleClause>		clauses;
			bool					isDynamic = false;   // trailing `dynamic` marker: watched in [Dynamic] mode
		};

		struct FormIdGroupEntry
		{
			std::string				suffix;
			std::vector<UInt32>		formIDs;
		};

		// [EquipSkillGroups] -- actor-value (skill/attribute/stat) threshold groups.
		// Evaluated after [EquipRules] and before the legacy faction/race groups.
		struct StatClause
		{
			UInt32			avCode;
			RuleClause::Op	op;
			SInt32			num;
			bool			useBase;
			StatClause() : avCode(0), op(RuleClause::kOp_EQ), num(0), useBase(false) {}
		};

		struct StatGroupEntry
		{
			std::string				suffix;
			std::vector<StatClause>	clauses;
		};

		static std::vector<EquipRule>			s_Rules;
		static std::vector<FormIdGroupEntry>	s_FactionGroups;
		static std::vector<FormIdGroupEntry>	s_ClassGroups;
		static std::vector<StatGroupEntry>		s_StatGroups;
		// overrides. Disabled by default; enable with [HeadOverride] Enabled=1.
		// Reads are bounds-hardened and wrapped in SEH so a bad entry degrades
		// gracefully.

		static bool s_HeadOverride = false;

		static FILE*	s_LogFile = nullptr;
		static bool		s_LogEnabled = true;
		static bool		s_DebugMisses = false;	// [Settings] DebugMisses
		static int		s_LogIndent = 0;

		// [Dynamic] -- opt-in live watcher for rules carrying the `dynamic` marker.
		// v1 only understands `lovers:` and `wtr:` clauses as dynamic sources.
		static bool		s_DynamicEnabled = false;
		static UInt32	s_DynamicIntervalMs = 250;
		static bool		s_DynamicHasWeather = false;
		static bool		s_DynamicHasLovers = false;
		static int		s_LogFlushCounter = 0;
		static char		s_IndentBuf[64] = {};

		static void Log(const char* fmt, ...)
		{
			if (!s_LogEnabled || !s_LogFile) return;

			if (s_IndentBuf[0])
				fputs(s_IndentBuf, s_LogFile);

			va_list args;
			va_start(args, fmt);
			vfprintf(s_LogFile, fmt, args);
			va_end(args);

			fputc('\n', s_LogFile);

			if (++s_LogFlushCounter >= 16)
			{
				fflush(s_LogFile);
				s_LogFlushCounter = 0;
			}
		}

		static void LogIndent(void)
		{
			s_LogIndent++;
			if (s_LogIndent * 2 < (int)sizeof(s_IndentBuf) - 1)
			{
				s_IndentBuf[s_LogIndent * 2] = ' ';
				s_IndentBuf[s_LogIndent * 2 - 1] = ' ';
			}
		}

		static void LogOutdent(void)
		{
			if (s_LogIndent > 0)
			{
				s_LogIndent--;
				s_IndentBuf[s_LogIndent * 2] = 0;
			}
		}

		static void Trim(std::string& s)
		{
			while (!s.empty() && (s.back() == ' ' || s.back() == '\r')) s.pop_back();
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
		}

		static void Lowercase(std::string& s)
		{
			for (auto& c : s) c = (char)std::tolower((unsigned char)c);
		}

		static bool FileExists(const char* path)
		{
			if (!path || !path[0]) return false;
			if (g_FileFinder && *g_FileFinder)
				return (*g_FileFinder)->FindFile(path, 0,
					::FileFinder::FindFile_LooseFileOnly, -1)
					!= ::FileFinder::kFileStatus_NotFound;
			return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
		}

		// Allocate a TESModel/TESTexture through the game's own constructor.
		// memcpy'ing a live object (the old code) copies part-specific fields
		// and leaks the BSString buffer, because the destructor never runs.
		static TESModel* NewModel(void)
		{
			TESModel* m = (TESModel*)FormHeap_Allocate(sizeof(TESModel));
			if (!m) return nullptr;
			ThisStdCall(kTESModelCtor, m);
			return m;
		}

		static void DeleteModel(TESModel* m)
		{
			if (!m) return;
			ThisStdCall(kTESModelDtor, m);
			FormHeap_Free(m);
		}

		static TESTexture* NewTexture(void)
		{
			TESTexture* t = (TESTexture*)FormHeap_Allocate(sizeof(TESTexture));
			if (!t) return nullptr;
			ThisStdCall(kTESTextureCtor, t);
			return t;
		}

		static void DeleteTexture(TESTexture* t)
		{
			if (!t) return;
			ThisStdCall(kTESTextureDtor, t);
			FormHeap_Free(t);
		}

		static void FreeCachedModels()
		{
			for (auto& [key, model] : s_ModelCache)
				DeleteModel(model);
			s_ModelCache.clear();
		}

		// ---- clause parsing ----

		static bool IsHexToken(const std::string& s)
		{
			if (s.empty()) return false;
			for (char c : s)
				if (!isxdigit((unsigned char)c)) return false;
			return true;
		}

		static UInt32 ParseHex(const std::string& s)
		{
			return (UInt32)strtoul(s.c_str(), nullptr, 16);
		}

		static bool ParseOp(const std::string& s, RuleClause::Op& op)
		{
			if (s == "==") { op = RuleClause::kOp_EQ; return true; }
			if (s == "!=") { op = RuleClause::kOp_NE; return true; }
			if (s == "<=") { op = RuleClause::kOp_LE; return true; }
			if (s == ">=") { op = RuleClause::kOp_GE; return true; }
			if (s == "<")  { op = RuleClause::kOp_LT; return true; }
			if (s == ">")  { op = RuleClause::kOp_GT; return true; }
			return false;
		}

		static bool ParseClause(const std::string& raw, RuleClause& out)
		{
			std::vector<std::string> toks;
			size_t s = 0;
			while (s <= raw.size())
			{
				size_t c = raw.find(':', s);
				toks.push_back((c == std::string::npos) ? raw.substr(s) : raw.substr(s, c - s));
				if (c == std::string::npos) break;
				s = c + 1;
			}
			if (toks.empty() || toks[0].empty()) return false;

			std::string type = toks[0];
			Trim(type);
			Lowercase(type);

			auto param = [&]() -> std::string {
				return (toks.size() > 1) ? toks[1] : std::string();
			};

			if (type == "npc")
			{
				std::string p = param();
				if (!IsHexToken(p)) return false;
				out.type = RuleClause::kType_NPC; out.formID = ParseHex(p); return true;
			}
			if (type == "fac")
			{
				std::string p = param();
				if (!IsHexToken(p)) return false;
				out.type = RuleClause::kType_Faction; out.formID = ParseHex(p); return true;
			}
			if (type == "class")
			{
				std::string p = param();
				if (!IsHexToken(p)) return false;
				out.type = RuleClause::kType_Class; out.formID = ParseHex(p); return true;
			}
			if (type == "ws")
			{
				std::string p = param();
				if (!IsHexToken(p)) return false;
				out.type = RuleClause::kType_Worldspace; out.formID = ParseHex(p); return true;
			}
			if (type == "cell")
			{
				std::string p = param();
				if (!IsHexToken(p)) return false;
				out.type = RuleClause::kType_Cell; out.formID = ParseHex(p); return true;
			}
			if (type == "race")
			{
				std::string p = param();
				if (IsHexToken(p))
				{
					out.type = RuleClause::kType_Race; out.formID = ParseHex(p); out.strParam.clear();
					return true;
				}
				out.type = RuleClause::kType_Race; out.formID = 0;
				out.strParam = p;
				Trim(out.strParam);
				Lowercase(out.strParam);
				return !out.strParam.empty();
			}
			if (type == "racegroup" || type == "racegrp")
			{
				// racegroup:<group number from [EquipRaceGroups]>
				// e.g. `racegroup:0` matches every race listed under `0=...`.
				std::string p = param();
				Trim(p);
				if (p.empty()) return false;
				char* end = nullptr;
				long groupNum = strtol(p.c_str(), &end, 10);
				if (end == p.c_str() || *end != '\0' || groupNum < 0) return false;
				out.type = RuleClause::kType_RaceGroup;
				out.formID = (UInt32)groupNum;
				out.strParam.clear();
				return true;
			}
			if (type == "inv" || type == "qst")
			{
				if (toks.size() < 4) return false;
				if (!IsHexToken(toks[1])) return false;
				out.type = (type == "inv") ? RuleClause::kType_InvCount : RuleClause::kType_QuestStage;
				out.formID = ParseHex(toks[1]);
				if (!ParseOp(toks[2], out.op)) return false;
				out.num = (SInt32)strtol(toks[3].c_str(), nullptr, 10);
				return true;
			}
			if (type == "gst")
			{
				// gst:<editorID>:<op>:<num>
				if (toks.size() < 4) return false;
				out.type = RuleClause::kType_GMST;
				out.formID = 0;
				out.strParam = toks[1];
				Trim(out.strParam);
				if (!ParseOp(toks[2], out.op)) return false;
				out.num = (SInt32)strtol(toks[3].c_str(), nullptr, 10);
				out.fnum = strtod(toks[3].c_str(), nullptr);
				return !out.strParam.empty();
			}
			if (type == "qvar")
			{
				// qvar:<questFormID>:<name|idx>:<op>:<num>
				if (toks.size() < 5) return false;
				if (!IsHexToken(toks[1])) return false;
				out.type = RuleClause::kType_QuestVar;
				out.formID = ParseHex(toks[1]);
				out.strParam = toks[2];
				Trim(out.strParam);
				if (IsHexToken(out.strParam))
				{
					out.varIndex = ParseHex(out.strParam);
					out.byName = false;
					out.strParam.clear();
				}
				else
				{
					out.byName = true;
					Lowercase(out.strParam);
				}
				if (!ParseOp(toks[3], out.op)) return false;
				out.num = (SInt32)strtol(toks[4].c_str(), nullptr, 10);
				return true;
			}
			if (type == "wtr")
			{
				std::string p = param();
				if (IsHexToken(p))
				{
					out.type = RuleClause::kType_Weather; out.formID = ParseHex(p); out.strParam.clear();
					return true;
				}
				out.type = RuleClause::kType_Weather; out.formID = 0;
				out.strParam = p;
				Trim(out.strParam);
				Lowercase(out.strParam);
				return !out.strParam.empty();
			}
			if (type == "lovers")
			{
				// lovers:scene
				// lovers:role:off|def
				// lovers:pos|stage|group:<op>:<n>
				if (toks.size() < 2) return false;
				std::string sub = toks[1];
				Trim(sub);
				Lowercase(sub);

				out.type = RuleClause::kType_Lovers;

				if (sub == "scene")
				{
					out.loversKind = RuleClause::kLovers_Scene;
					return true;
				}
				if (sub == "role")
				{
					if (toks.size() < 3) return false;
					std::string role = toks[2];
					Trim(role);
					Lowercase(role);
					out.loversKind = RuleClause::kLovers_Role;
					if (role == "off") { out.loversRole = RuleClause::kLoversRole_Off; return true; }
					if (role == "def") { out.loversRole = RuleClause::kLoversRole_Def; return true; }
					return false;
				}
				if (sub == "pos" || sub == "stage" || sub == "group")
				{
					if (toks.size() < 4) return false;
					out.loversKind = (sub == "pos") ? RuleClause::kLovers_Pos
						: (sub == "stage") ? RuleClause::kLovers_Stage
						: RuleClause::kLovers_Group;
					if (!ParseOp(toks[2], out.op)) return false;
					out.num = (SInt32)strtol(toks[3].c_str(), nullptr, 10);
					return true;
				}
				return false;
			}
			if (type == "dead" || type == "alive")
			{
				out.type = RuleClause::kType_Dead;
				out.num = (type == "dead") ? 1 : 0;
				return true;
			}
			return false;
		}

		// ---- condition evaluators ----

		static bool CompareNum(SInt32 value, RuleClause::Op op, SInt32 num)
		{
			switch (op)
			{
			case RuleClause::kOp_EQ: return value == num;
			case RuleClause::kOp_NE: return value != num;
			case RuleClause::kOp_LT: return value < num;
			case RuleClause::kOp_LE: return value <= num;
			case RuleClause::kOp_GT: return value > num;
			case RuleClause::kOp_GE: return value >= num;
			}
			return false;
		}

		static bool CompareFloat(double value, RuleClause::Op op, double num)
		{
			const double eps = 1e-6;
			switch (op)
			{
			case RuleClause::kOp_EQ: return std::fabs(value - num) <= eps;
			case RuleClause::kOp_NE: return std::fabs(value - num) > eps;
			case RuleClause::kOp_LT: return value < num;
			case RuleClause::kOp_LE: return value <= num + eps;
			case RuleClause::kOp_GT: return value > num;
			case RuleClause::kOp_GE: return value >= num - eps;
			}
			return false;
		}

		static const char* GetRaceFullName(TESRace* race)
		{
			if (!race) return nullptr;
			TESFullName* fn = race->GetFullName();
			return (fn && fn->name.m_data) ? fn->name.m_data : nullptr;
		}

		static bool RaceNameEquals(const char* raceName, const char* target)
		{
			if (!raceName || !target) return false;
			std::string a(raceName), b(target);
			Lowercase(a);
			Lowercase(b);
			return a == b;
		}

		static bool NpcInFaction(TESNPC* npc, UInt32 factionFormID)
		{
			if (!npc) return false;
			TESActorBaseData::FactionListEntry* e = &npc->actorBaseData.factionList;
			while (e)
			{
				if (e->data && e->data->faction &&
					(e->data->faction->refID & 0xFFFFFF) == (factionFormID & 0xFFFFFF))
					return true;
				e = e->next;
			}
			return false;
		}

		static SInt32 CountInventoryItem(TESObjectREFR* ref, UInt32 formID)
		{
			if (!ref) return 0;
			ExtraContainerChanges* changes = ExtraContainerChanges::GetForRef(ref);
			if (!changes || !changes->data || !changes->data->objList) return 0;

			SInt32 total = 0;
			for (tList<ExtraContainerChanges::EntryData>::Iterator it = changes->data->objList->Begin();
				!it.End(); ++it)
			{
				if (!it->type || (it->type->refID & 0xFFFFFF) != (formID & 0xFFFFFF)) continue;

				SInt32 count = it->countDelta;
				if (it->extendData)
				{
					for (tList<ExtraDataList>::Iterator xIt = it->extendData->Begin();
						!xIt.End(); ++xIt)
					{
						ExtraCount* xCount = (ExtraCount*)xIt->GetByType(kExtraData_Count);
						if (xCount) { count = xCount->count; break; }
					}
				}
				total += count;
			}
			return total;
		}

		// ---- Lovers framework state ----
		// "Lovers with PK.esm" exposes the whole series' scene state. Every
		// participant carries marker clothing whose *inventory count* is the
		// value (xLoversCmnSetItemCount sets it absolutely); the quest carries
		// the same numbers as variables. Low 24 bits, so load order is free.
		static constexpr UInt32 kLoversQuestID    = 0x0015AC;	// xLoversQuest
		static constexpr UInt32 kLoversIdentifier = 0x00080C;	// xLoversPkrIdentifier
		static constexpr UInt32 kLoversOff        = 0x03BFCF;	// xLoversOff
		static constexpr UInt32 kLoversDef        = 0x03D454;	// xLoversDef
		static constexpr UInt32 kLoversSPosM      = 0x002A2D;	// xLoversSPosM
		static constexpr UInt32 kLoversStageM     = 0x002A2E;	// xLoversStageM
		static constexpr UInt32 kLoversSPosGroupM = 0x000812;	// xLoversPkrSPosGroupM

		static TESQuest* GetLoversQuest(void)
		{
			static SInt32 s_modIndex = -1;	// -1 unknown, -2 not loaded
			if (!g_dataHandler || !*g_dataHandler) return nullptr;

			if (s_modIndex == -1)
			{
				s_modIndex = -2;
				for (UInt32 i = 0; i < 0xFF; i++)
				{
					ModEntry::Data* m = (*g_dataHandler)->modsByID[i];
					if (m && m->name[0] && !_stricmp(m->name, "Lovers with PK.esm"))
					{
						s_modIndex = (SInt32)i;
						break;
					}
				}
			}
			if (s_modIndex < 0) return nullptr;

			TESForm* form = LookupFormByID(((UInt32)s_modIndex << 24) | kLoversQuestID);
			if (!form || form->typeID != kFormType_Quest) return nullptr;
			return (TESQuest*)form;
		}

		// Probed once, on first use. Everything Lovers-specific - clause
		// evaluation, the marker-item skip, the state readout - is inert until
		// this returns true, so an install without the framework runs none of it.
		static bool LoversAvailable(void)
		{
			static SInt32 s_state = -1;		// -1 unknown, 0 absent, 1 present
			if (s_state < 0)
			{
				s_state = GetLoversQuest() ? 1 : 0;
				if (s_state)
					Log("[Lovers] framework detected");
			}
			return s_state == 1;
		}

		// Variable names are looked up case-insensitively by walking the
		// compiled script's variable list, so we don't depend on the game's
		// own (case sensitive) name lookup or on declaration order.
		static UInt32 FindScriptVar(Script* script, const char* name)
		{
			if (!script || !name) return 0xFFFFFFFF;
			for (Script::VarInfoEntry* e = &script->varList; e; e = e->next)
			{
				if (e->data && e->data->name.m_data && !_stricmp(e->data->name.m_data, name))
					return e->data->idx;
			}
			return 0xFFFFFFFF;
		}

		// Ref variables are declared in Script::refList (name + event-list slot);
		// normal compiled locals live in Script::varList. The participant refs are
		// ref-typed, so look there first, then fall back to varList.
		static UInt32 FindRefScriptVar(Script* script, const char* name)
		{
			if (!script || !name) return 0xFFFFFFFF;
			for (Script::RefListEntry* e = &script->refList; e; e = e->next)
			{
				if (e->var && e->var->name.m_data && e->var->name.m_data[0] &&
					!_stricmp(e->var->name.m_data, name))
					return e->var->varIdx;
			}
			return 0xFFFFFFFF;
		}

		// A ref-typed script variable stores the form ID, not a pointer
		// (xOBSE FunctionScripts: *((UInt32*)&var->data) = form->refID), so it
		// is resolved through the form table and is safe to dereference.
		static TESObjectREFR* GetLoversRefVar(const char* name)
		{
			static int s_diagLeft = 4;
			const bool diag = s_diagLeft > 0;
			if (diag) --s_diagLeft;

			TESQuest* quest = GetLoversQuest();
			if (!quest || !quest->scriptable.script)
			{
				if (diag) Log("[LoversRef] '%s': no quest/script (quest=%p)", name, quest);
				return nullptr;
			}
			Script* script = quest->scriptable.script;

			UInt32 refIdx = FindRefScriptVar(script, name);
			UInt32 varIdx = FindScriptVar(script, name);
			UInt32 idx = (refIdx != 0xFFFFFFFF) ? refIdx : varIdx;
			if (diag)
			{
				Log("[LoversRef] '%s': quest=%08X script=%p refListIdx=%08X varListIdx=%08X",
					name, quest->refID, script, refIdx, varIdx);
			}
			if (diag && idx == 0xFFFFFFFF)
			{
				int n = 0;
				for (Script::RefListEntry* e = &script->refList; e && n < 80; e = e->next, ++n)
				{
					if (e->var && e->var->name.m_data)
						Log("[LoversRef]   ref '%s' idx=%u", e->var->name.m_data, e->var->varIdx);
				}
			}
			if (idx == 0xFFFFFFFF) return nullptr;

			ScriptEventList* el = EventListFromForm(quest);
			if (!el)
			{
				if (diag) Log("[LoversRef] '%s': no event list", name);
				return nullptr;
			}

			ScriptEventList::Var* v = el->GetVariable(idx);
			if (!v)
			{
				if (diag) Log("[LoversRef] '%s': event list has no var idx=%u", name, idx);
				return nullptr;
			}

			UInt32 formID = *((UInt32*)&v->data);
			TESForm* form = formID ? LookupFormByID(formID) : nullptr;
			if (diag)
				Log("[LoversRef] '%s': idx=%u formID=%08X form=%p isRef=%d",
					name, idx, formID, form, (form && form->IsReference()) ? 1 : 0);
			if (!form || !form->IsReference()) return nullptr;
			return (TESObjectREFR*)form;
		}

		static bool GetLoversVar(const char* name, SInt32& out)
		{
			TESQuest* quest = GetLoversQuest();
			if (!quest || !quest->scriptable.script) return false;

			UInt32 idx = FindScriptVar(quest->scriptable.script, name);
			if (idx == 0xFFFFFFFF) return false;

			ScriptEventList* el = EventListFromForm(quest);
			if (!el) return false;

			ScriptEventList::Var* v = el->GetVariable(idx);
			if (!v) return false;

			out = (SInt32)v->data;
			return true;
		}

		static SInt32 GetQuestCurrentStage(UInt32 questFormID)
		{
			TESForm* form = LookupFormByID(questFormID);
			if (!form || form->typeID != kFormType_Quest) return -1;
			return ((TESQuest*)form)->stageIndex;
		}

		static SInt32 GetQuestVariableValue(UInt32 questFormID, const std::string& varName, UInt32 varIndex, bool byName)
		{
			TESForm* form = LookupFormByID(questFormID);
			if (!form || form->typeID != kFormType_Quest) return 0;
			TESQuest* quest = (TESQuest*)form;
			if (!quest->scriptable.script) return 0;

			UInt32 idx = varIndex;
			if (byName)
			{
				Script::VariableInfo* vi = quest->scriptable.script->GetVariableByName(varName.c_str());
				if (!vi) return 0;
				idx = vi->idx;
			}

			ScriptEventList* el = EventListFromForm(quest);
			if (!el) return 0;
			ScriptEventList::Var* v = el->GetVariable(idx);
			if (!v) return 0;
			return (SInt32)v->data;
		}

		static TESWeather* GetCurrentWeather()
		{
			Sky* sky = Sky::GetSingleton();
			return (sky) ? sky->firstWeather : nullptr;
		}

		static bool WeatherMatches(const RuleClause& c)
		{
			TESWeather* w = GetCurrentWeather();
			if (!w) return false;

			if (c.formID)
				return (w->refID & 0xFFFFFF) == (c.formID & 0xFFFFFF);

			// precipType is ucWeatherData[0xB] - a bitmask, NOT the kType_* enum:
			// 1 pleasant, 2 cloudy, 4 rain, 8 snow (TESWeather::IsPleasant/IsCloudy/
			// IsRain/IsSnow in the decomp).
			const UInt8 bits = w->precipType;
			if      (c.strParam == "none")     return bits == 0;
			else if (c.strParam == "pleasant" ||
					 c.strParam == "clear")    return (bits & 1) != 0;
			else if (c.strParam == "cloudy")   return (bits & 2) != 0;
			else if (c.strParam == "rain" ||
					 c.strParam == "rainy")    return (bits & 4) != 0;
			else if (c.strParam == "snow" ||
					 c.strParam == "snowy")    return (bits & 8) != 0;
			return false;
		}

		// Body/head handlers only receive a TESNPC. The body-model-A hook stashes
		// the actor reference it saw on the caller's stack (TESNPC::InitParts'
		// apRef); accept it only if it still looks like a reference to that NPC.
		static TESObjectREFR* ValidateBodyActorRef(TESNPC* npc, TESObjectREFR* ref)
		{
			if (!ref || !npc) return nullptr;
			__try
			{
				if (!ref->IsActor()) return nullptr;
				if (ref->baseForm != (TESForm*)npc) return nullptr;
				return ref;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return nullptr;
			}
		}

		static void RecordBodyActorRef(TESNPC* npc, TESObjectREFR* ref)
		{
			if (!npc || !ref) return;
			AcquireSRWLockExclusive(&g_actorRefByNPCLock);
			g_actorRefByNPC[npc] = ref;
			ReleaseSRWLockExclusive(&g_actorRefByNPCLock);
			if (s_DebugMisses)
			{
				static TESNPC* s_lastRecord = nullptr;
				if (s_lastRecord != npc)
				{
					s_lastRecord = npc;
					Log("[RefMap] NPC=%08X -> ref=%08X", npc->refID, ref->refID);
				}
			}
		}

		static TESObjectREFR* BodyActorRefFor(TESNPC* npc)
		{
			if (!npc) return nullptr;

			if (TESObjectREFR* ref = ValidateBodyActorRef(npc, g_bodyActorRef))
				return ref;

			// Queued facegen head tasks can run after g_bodyActorRef has moved on;
			// fall back to the last ref recorded for this NPC by hook A.
			TESObjectREFR* mapped = nullptr;
			AcquireSRWLockShared(&g_actorRefByNPCLock);
			auto it = g_actorRefByNPC.find(npc);
			if (it != g_actorRefByNPC.end()) mapped = it->second;
			ReleaseSRWLockShared(&g_actorRefByNPCLock);
			return ValidateBodyActorRef(npc, mapped);
		}

		static std::string ResolveCategorySuffix(TESObjectREFR* Ref, TESNPC* NPC);

		// If InitParts runs on an actor whose facegen head already exists (e.g. a
		// post-death appearance/biped refresh), the engine leaves the old head
		// nodes alone - InitNaked only resets the biped body parts and InitParts
		// skips head creation when multithreaded facegen is on. For a dead actor
		// with a head suffix, detach the stale facegen nodes and let the normal
		// head-create path rebuild them from the deadcode-suffixed parameters.
		static void MaybeRefreshDeadHead(TESNPC* NPC)
		{
			if (!s_HeadOverride || !NPC) return;
			TESObjectREFR* ref = BodyActorRefFor(NPC);
			if (!ref || !ref->IsActor() || !ref->IsDead(false)) return;
			std::string cat = ResolveCategorySuffix(ref, NPC);
			if (cat.empty()) return;
			if (!g_bodyBipedAnim) return;

			// GetFaceNodeBiped / GetFaceNodeSkinned (TESObjectREFR, 0x4DDF90/0x4DDFD0).
			void* faceBiped = ThisStdCallRetn<void*, TESObjectREFR, void*>(0x004DDF90, ref, nullptr);
			void* faceSkinned = ThisStdCallRetn<void*, TESObjectREFR, void*>(0x004DDFD0, ref, nullptr);
			if (!faceBiped && !faceSkinned) return;   // fresh build: queued head handles it normally

			if (s_DebugMisses)
				Log("[Head] refresh: dead NPC=%08X cat='%s' face=%p skin=%p bipedAnim=%p",
					NPC->refID, cat.c_str(), faceBiped, faceSkinned, g_bodyBipedAnim);

			void* faces[2] = { faceBiped, faceSkinned };
			for (int fi = 0; fi < 2; ++fi)
			{
				void* face = faces[fi];
				if (!face) continue;
				void* parent = *(void**)((char*)face + 0x1C);   // NiAVObject::m_pkParent
				if (!parent) continue;
				void* out = nullptr;
				// NiNode::DetachChild(NiAVObject** out, NiAVObject* child) @ 0x70B120
				ThisStdCallRetn<void**, char, void**, void*>(0x0070B120, (char*)parent, &out, face);
			}

			// TESNPC::ClearFaceGenNodes @ 0x405CE0 - release cached head pointers.
			ThisStdCall(0x00405CE0, NPC);
			// TESNPC::LinearFaceGenHeadLoad @ 0x525A70 - rebuilds via CreateHead -> GetFaceGenData.
			ThisStdCall(0x00525A70, NPC, ref, g_bodyBipedAnim);

			// LinearFaceGenHeadLoad calls CreateHead(..., abPrepareObjects=false), so
			// no shader/texture prep is done there. Without this the new head is
			// invisible. SexChange does the same prepare explicitly after its
			// LinearFaceGenHeadLoad.
			void* newBiped = ThisStdCallRetn<void*, TESObjectREFR, void*>(0x004DDF90, ref, nullptr);
			void* newSkinned = ThisStdCallRetn<void*, TESObjectREFR, void*>(0x004DDFD0, ref, nullptr);
			if (newBiped || newSkinned)
			{
				FaceGenHeadParameters* data = (FaceGenHeadParameters*)FormHeap_Allocate(sizeof(FaceGenHeadParameters));
				if (data)
				{
					ThisStdCall(0x00527C90, data);                       // FaceGenHeadParameters ctor
					ThisStdCall(0x0052CD50, NPC->race.race, NPC, data);   // TESRace::GetFaceGenData
					if (newBiped)
						((void (__cdecl*)(void*, void*))0x005551C0)(newBiped, data);   // PrepareHeadForShaders
					if (newSkinned)
						((void (__cdecl*)(void*, void*))0x005551C0)(newSkinned, data);
					ThisStdCall(0x00526CE0, data);                       // FaceGenHeadParameters dtor
					FormHeap_Free(data);
				}
			}

			if (s_DebugMisses)
			{
				unsigned cntB = newBiped ? *(unsigned short*)((char*)newBiped + 0xB6) : 0;
				unsigned cntS = newSkinned ? *(unsigned short*)((char*)newSkinned + 0xB6) : 0;
				Log("[Head] post-rebuild child shapes: biped=%u skinned=%u", cntB, cntS);
			}
		}

		static int GetRaceGroup(const char* raceName);

		static bool EvaluateClause(const RuleClause& c, TESObjectREFR* Ref, TESNPC* NPC)
		{
			switch (c.type)
			{
			case RuleClause::kType_NPC:
				return NPC && (NPC->refID & 0xFFFFFF) == (c.formID & 0xFFFFFF);

			case RuleClause::kType_Race:
				if (!NPC || !NPC->race.race) return false;
				if (c.formID)
					return (NPC->race.race->refID & 0xFFFFFF) == (c.formID & 0xFFFFFF);
				return RaceNameEquals(GetRaceFullName(NPC->race.race), c.strParam.c_str());

			case RuleClause::kType_RaceGroup:
			{
				if (!NPC || !NPC->race.race) return false;
				const int g = GetRaceGroup(GetRaceFullName(NPC->race.race));
				return g >= 0 && (UInt32)g == c.formID;
			}

			case RuleClause::kType_Faction:
				return NpcInFaction(NPC, c.formID);

			case RuleClause::kType_Class:
				return NPC && NPC->npcClass && (NPC->npcClass->refID & 0xFFFFFF) == (c.formID & 0xFFFFFF);

			case RuleClause::kType_InvCount:
				return CompareNum(CountInventoryItem(Ref, c.formID), c.op, c.num);

			case RuleClause::kType_Worldspace:
				return Ref && Ref->parentCell && Ref->parentCell->worldSpace &&
					(Ref->parentCell->worldSpace->refID & 0xFFFFFF) == (c.formID & 0xFFFFFF);

			case RuleClause::kType_Cell:
				return Ref && Ref->parentCell && (Ref->parentCell->refID & 0xFFFFFF) == (c.formID & 0xFFFFFF);

			case RuleClause::kType_QuestStage:
				return CompareNum(GetQuestCurrentStage(c.formID), c.op, c.num);

			case RuleClause::kType_Weather:
				return WeatherMatches(c);

			case RuleClause::kType_GMST:
			{
				SettingInfo* info = nullptr;
				if (!GetGameSetting(c.strParam.c_str(), &info) || !info) return false;
				switch (info->Type())
				{
				case SettingInfo::kSetting_Float:     return CompareFloat(info->f, c.op, c.fnum);
				case SettingInfo::kSetting_Integer:  return CompareNum(info->i, c.op, c.num);
				case SettingInfo::kSetting_Unsigned: return CompareNum((SInt32)info->u, c.op, c.num);
				case SettingInfo::kSetting_Bool:     return CompareNum(info->b ? 1 : 0, c.op, c.num);
				default: return false;
				}
			}

			case RuleClause::kType_QuestVar:
				return CompareNum(GetQuestVariableValue(c.formID, c.strParam, c.varIndex, c.byName), c.op, c.num);

			case RuleClause::kType_Dead:
			{
				if (!Ref || !Ref->IsActor()) return false;
				return Ref->IsDead(false) == (c.num != 0);
			}

			case RuleClause::kType_Lovers:
			{
				// Inert unless the framework is actually loaded, so the marker
				// ids can never collide with an unrelated mod's items.
				if (!LoversAvailable()) return false;

				// Equipment path: we have the actor, so read its own markers.
				// Body/head path: no reference is available, so fall back to the
				// quest state, which is shared by both participants anyway.
				if (Ref)
				{
					const SInt32 pos   = CountInventoryItem(Ref, kLoversSPosM);
					const SInt32 group = CountInventoryItem(Ref, kLoversSPosGroupM);
					const SInt32 stage = CountInventoryItem(Ref, kLoversStageM);
					const bool isOff   = CountInventoryItem(Ref, kLoversOff) > 0;
					const bool isDef   = CountInventoryItem(Ref, kLoversDef) > 0;

					// Remember anyone actually in a scene so the dynamic watcher can
					// poll participants without relying on the unused legacy quest refs.
					if (CountInventoryItem(Ref, kLoversIdentifier) > 0)
						g_loversSeenRefs.insert(Ref->refID);

					// Author-facing readout: one line per actor per state change,
					// so rule numbers can be read straight out of the log.
					static UInt32 s_logRef = 0;
					static SInt32 s_logPos = -1;
					static SInt32 s_logStage = -1;
					if (Ref->refID != s_logRef || pos != s_logPos || stage != s_logStage)
					{
						s_logRef = Ref->refID;
						s_logPos = pos;
						s_logStage = stage;
						Log("[Lovers] %08X role=%s pos=%d group=%d stage=%d%s",
							Ref->refID, isOff ? "off" : (isDef ? "def" : "none"),
							pos, group, stage,
							CountInventoryItem(Ref, kLoversIdentifier) > 0 ? "" : " (not in a scene)");
					}

					switch (c.loversKind)
					{
					case RuleClause::kLovers_Scene:
						return CountInventoryItem(Ref, kLoversIdentifier) > 0;
					case RuleClause::kLovers_Role:
						return (c.loversRole == RuleClause::kLoversRole_Off) ? isOff : isDef;
					case RuleClause::kLovers_Pos:
						return CompareNum(pos, c.op, c.num);
					case RuleClause::kLovers_Stage:
						return CompareNum(stage, c.op, c.num);
					case RuleClause::kLovers_Group:
						return CompareNum(group, c.op, c.num);
					default:
						return false;
					}
				}

				// No actor reference (body/head handlers). Resolve the actor the
				// long way round: the quest holds both participants as refs, and a
				// ref variable stores the form ID, so we can find out whether the
				// NPC being processed is one of them and read its own markers.
				TESObjectREFR* off = GetLoversRefVar("offence");
				TESObjectREFR* def = GetLoversRefVar("deffence");

				const bool isOff = off && off->baseForm == (TESForm*)NPC;
				const bool isDef = def && def->baseForm == (TESForm*)NPC;

				if (isOff || isDef)
				{
					TESObjectREFR* actor = isOff ? off : def;
					const SInt32 pos   = CountInventoryItem(actor, kLoversSPosM);
					const SInt32 group = CountInventoryItem(actor, kLoversSPosGroupM);
					const SInt32 stage = CountInventoryItem(actor, kLoversStageM);

					switch (c.loversKind)
					{
					case RuleClause::kLovers_Scene:
						return CountInventoryItem(actor, kLoversIdentifier) > 0;
					case RuleClause::kLovers_Role:
						return (c.loversRole == RuleClause::kLoversRole_Off) ? isOff : isDef;
					case RuleClause::kLovers_Pos:
						return CompareNum(pos, c.op, c.num);
					case RuleClause::kLovers_Stage:
						return CompareNum(stage, c.op, c.num);
					case RuleClause::kLovers_Group:
						return CompareNum(group, c.op, c.num);
					default:
						return false;
					}
				}

				// Participants unknown: keep the shared quest value for the two
				// clauses that mean anything without an actor.
				SInt32 pos = 0;
				if (!GetLoversVar("spos", pos)) return false;
				switch (c.loversKind)
				{
				case RuleClause::kLovers_Scene:
					return pos > 0;
				case RuleClause::kLovers_Pos:
					return CompareNum(pos, c.op, c.num);
				default:
					return false;
				}
			}
			}
			return false;
		}

		static bool EvaluateRule(const EquipRule& rule, TESObjectREFR* Ref, TESNPC* NPC)
		{
			if (rule.clauses.empty()) return false;
			for (auto& c : rule.clauses)
				if (!EvaluateClause(c, Ref, NPC)) return false;
			return true;
		}

		static const EquipRule* FindMatchingRule(TESObjectREFR* Ref, TESNPC* NPC)
		{
			for (auto& r : s_Rules)
				if (EvaluateRule(r, Ref, NPC)) return &r;
			return nullptr;
		}

		static const char* MatchLegacyFactionGroup(TESNPC* NPC)
		{
			for (auto& g : s_FactionGroups)
				for (auto id : g.formIDs)
					if (NpcInFaction(NPC, id)) return g.suffix.c_str();
			return nullptr;
		}

		static const char* MatchLegacyClassGroup(TESNPC* NPC)
		{
			if (!NPC || !NPC->npcClass) return nullptr;
			UInt32 cls = NPC->npcClass->refID & 0xFFFFFF;
			for (auto& g : s_ClassGroups)
				for (auto id : g.formIDs)
					if ((id & 0xFFFFFF) == cls) return g.suffix.c_str();
			return nullptr;
		}

		// ---- [EquipSkillGroups] actor-value (skill/stat) name lookup + evaluation ----
		// Covers the Oblivion ActorValue enum: attributes, derived stats and the 21 skills.
		// Names compare case-insensitively with spaces/underscores/hyphens ignored.

		struct ActorValueNameEntry { const char* name; UInt32 code; };
		static const ActorValueNameEntry kActorValueNames[] = {
			{ "strength", kActorVal_Strength },
			{ "intelligence", kActorVal_Intelligence },
			{ "willpower", kActorVal_Willpower },
			{ "agility", kActorVal_Agility },
			{ "speed", kActorVal_Speed },
			{ "endurance", kActorVal_Endurance },
			{ "personality", kActorVal_Personality },
			{ "luck", kActorVal_Luck },
			{ "health", kActorVal_Health },
			{ "magicka", kActorVal_Magicka },
			{ "fatigue", kActorVal_Fatigue },
			{ "encumbrance", kActorVal_Encumbrance },
			{ "armorer", kActorVal_Armorer },
			{ "athletics", kActorVal_Athletics },
			{ "blade", kActorVal_Blade },
			{ "block", kActorVal_Block },
			{ "blunt", kActorVal_Blunt },
			{ "handtohand", kActorVal_HandToHand },
			{ "heavyarmor", kActorVal_HeavyArmor },
			{ "alchemy", kActorVal_Alchemy },
			{ "alteration", kActorVal_Alteration },
			{ "conjuration", kActorVal_Conjuration },
			{ "destruction", kActorVal_Destruction },
			{ "illusion", kActorVal_Illusion },
			{ "mysticism", kActorVal_Mysticism },
			{ "restoration", kActorVal_Restoration },
			{ "acrobatics", kActorVal_Acrobatics },
			{ "lightarmor", kActorVal_LightArmor },
			{ "marksman", kActorVal_Marksman },
			{ "mercantile", kActorVal_Mercantile },
			{ "security", kActorVal_Security },
			{ "sneak", kActorVal_Sneak },
			{ "speechcraft", kActorVal_Speechcraft },
			{ "aggression", kActorVal_Aggression },
			{ "confidence", kActorVal_Confidence },
			{ "energy", kActorVal_Energy },
			{ "responsibility", kActorVal_Responsibility },
			{ "bounty", kActorVal_Bounty },
			{ "fame", kActorVal_Fame },
			{ "infamy", kActorVal_Infamy },
			{ "magickamultiplier", kActorVal_MagickaMultiplier },
			{ "nighteyebonus", kActorVal_NightEyeBonus },
			{ "attackbonus", kActorVal_AttackBonus },
			{ "defendbonus", kActorVal_DefendBonus },
			{ "castingpenalty", kActorVal_CastingPenalty },
			{ "blindness", kActorVal_Blindness },
			{ "chameleon", kActorVal_Chameleon },
			{ "invisibility", kActorVal_Invisibility },
			{ "paralysis", kActorVal_Paralysis },
			{ "silence", kActorVal_Silence },
			{ "confusion", kActorVal_Confusion },
			{ "detectitemrange", kActorVal_DetectItemRange },
			{ "spellabsorbchance", kActorVal_SpellAbsorbChance },
			{ "spellreflectchance", kActorVal_SpellReflectChance },
			{ "swimspeedmultiplier", kActorVal_SwimSpeedMultiplier },
			{ "waterbreathing", kActorVal_WaterBreathing },
			{ "waterwalking", kActorVal_WaterWalking },
			{ "stuntedmagicka", kActorVal_StuntedMagicka },
			{ "detectliferange", kActorVal_DetectLifeRange },
			{ "reflectdamage", kActorVal_ReflectDamage },
			{ "telekinesis", kActorVal_Telekinesis },
			{ "resistfire", kActorVal_ResistFire },
			{ "resistfrost", kActorVal_ResistFrost },
			{ "resistdisease", kActorVal_ResistDisease },
			{ "resistmagic", kActorVal_ResistMagic },
			{ "resistnormalweapons", kActorVal_ResistNormalWeapons },
			{ "resistparalysis", kActorVal_ResistParalysis },
			{ "resistpoison", kActorVal_ResistPoison },
			{ "resistshock", kActorVal_ResistShock },
			{ "vampirism", kActorVal_Vampirism },
			{ "darkness", kActorVal_Darkness },
			{ "resistwaterdamage", kActorVal_ResistWaterDamage },
		};

		static bool LookupActorValueCode(const std::string& text, UInt32& outCode)
		{
			std::string norm;
			for (char ch : text)
			{
				if (ch == ' ' || ch == '\t' || ch == '_' || ch == '-') continue;
				norm.push_back((char)tolower((unsigned char)ch));
			}
			for (const auto& e : kActorValueNames)
				if (norm == e.name) { outCode = e.code; return true; }
			return false;
		}

		static bool ParseAvCodeToken(const std::string& text, UInt32& outCode);

		// Condition syntax: <ActorValue>:<op>:<n>  or  base:<ActorValue>:<op>:<n>
		// for the actor's base (unmodified) value instead of the current one.
		// A dynamic AddActorValues code can be used by prefixing it with 'av:'
		// (hex formID/code, e.g. av:0012ABCD:>=:50) - see EquipSkillGroups notes.
		static bool ParseStatClause(const std::string& text, StatClause& out)
		{
			std::vector<std::string> toks;
			size_t s = 0;
			while (true)
			{
				size_t c = text.find(':', s);
				std::string t = (c == std::string::npos) ? text.substr(s) : text.substr(s, c - s);
				Trim(t);
				toks.push_back(t);
				if (c == std::string::npos) break;
				s = c + 1;
			}
			size_t i = 0;
			if (toks.size() >= 1)
			{
				std::string p = toks[0];
				Lowercase(p);
				if (p == "base")
				{
					out.useBase = true;
					i = 1;
				}
			}
			bool isAv = false;
			if (i < toks.size())
			{
				std::string p = toks[i];
				Lowercase(p);
				if (p == "av")
				{
					isAv = true;
					i++;
				}
			}
			if (toks.size() - i != 3) return false;
			if (isAv)
			{
				if (!ParseAvCodeToken(toks[i], out.avCode)) return false;
			}
			else if (!LookupActorValueCode(toks[i], out.avCode)) return false;
			if (!ParseOp(toks[i + 1], out.op)) return false;
			out.num = (SInt32)strtol(toks[i + 2].c_str(), nullptr, 10);
			return true;
		}

		static bool ParseAvCodeToken(const std::string& text, UInt32& outCode)
		{
			std::string t = text;
			if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) t = t.substr(2);
			if (t.empty() || t.size() > 8) return false;
			for (char ch : t)
				if (!isxdigit((unsigned char)ch)) return false;
			outCode = (UInt32)strtoul(t.c_str(), nullptr, 16);
			return outCode != 0;
		}

		static bool AddActorValuesLoaded()
		{
			static int state = -1;
			if (state < 0) state = (GetModuleHandleA("AddActorValues.dll") != nullptr) ? 1 : 0;
			return state != 0;
		}

		static SInt32 ReadActorValue(TESObjectREFR* Ref, UInt32 code, bool useBase)
		{
			if (!Ref || !Ref->IsActor()) return 0;
			if (code >= kActorVal_OblivionMax)
			{
				// Dynamic AddActorValues code (also used by MenuQue extra skills).
				// It is the AV token's formID, so require the token to exist before
				// handing the code to the engine/AAV hook.
				if (!AddActorValuesLoaded()) return 0;
				if (!LookupFormByID(code)) return 0;
			}
			Actor* actor = OBLIVION_CAST(Ref, TESObjectREFR, Actor);
			if (!actor) return 0;
			if (useBase) return (SInt32)actor->GetBaseActorValue(code);
			return actor->GetActorValue(code);
		}

		static const StatGroupEntry* FindMatchingStatGroup(TESObjectREFR* Ref)
		{
			if (!Ref || !Ref->IsActor()) return nullptr;
			for (auto& g : s_StatGroups)
			{
				if (g.clauses.empty()) continue;
				bool ok = true;
				for (auto& c : g.clauses)
				{
					SInt32 value = ReadActorValue(Ref, c.avCode, c.useBase);
					if (!CompareNum(value, c.op, c.num)) { ok = false; break; }
				}
				if (ok) return &g;
			}
			return nullptr;
		}

		static int GetRaceGroup(const char* raceName)
		{
			if (!raceName) return -1;
			std::string lower(raceName);
			Lowercase(lower);
			auto it = s_RaceGroups.find(lower);
			return (it != s_RaceGroups.end()) ? it->second : -1;
		}

		static const char* GetNPCSuffix(UInt32 formID)
		{
			for (auto& [alias, targets] : s_NPCGroups)
				for (auto tid : targets)
					if ((tid & 0xFFFFFF) == (formID & 0xFFFFFF))
						return alias.c_str();
			return nullptr;
		}

		static const std::vector<UInt32>* GetInvisibleVisibleSlots(UInt32 formID)
		{
			auto it = s_InvisibleNPCs.find(formID & 0xFFFFFF);
			return (it != s_InvisibleNPCs.end()) ? &it->second : nullptr;
		}

		static bool ApplyTESModel(const std::string& overrideRel, TESModel* Model,
			ActorBodyModelData* ModelData, TESForm* ModelSource, int BodyPart)
		{
			std::string key = overrideRel;
			Lowercase(key);

			TESModel* ovModel = nullptr;
			auto it = s_ModelCache.find(key);
			if (it != s_ModelCache.end())
			{
				ovModel = it->second;
				Log("Reusing cached TESModel @ %08X", (UInt32)ovModel);
			}
			else
			{
				ovModel = NewModel();
				if (!ovModel) return false;
				if (!overrideRel.empty())
					ovModel->nifPath.Set(overrideRel.c_str());
				s_ModelCache[key] = ovModel;
				Log("Created TESModel @ %08X  path=%s", (UInt32)ovModel, overrideRel.c_str());
			}

			// chain to Blockhead so its scripted/override layers still apply on top
			if (g_BlockheadEquipInner)
			{
				typedef void (__stdcall *EquipFn)(ActorBodyModelData*, TESForm*, TESModel*, int);
				((EquipFn)g_BlockheadEquipInner)(ModelData, ModelSource, ovModel, BodyPart);
			}

			return true;
		}

		// ============================================================
		//  Category suffix resolution (shared by equipment + assets)
		// ============================================================

		static std::string ResolveCategorySuffix(TESObjectREFR* Ref, TESNPC* NPC)
		{
			const char* npcSuffix = NPC ? GetNPCSuffix(NPC->refID) : nullptr;
			if (npcSuffix) return npcSuffix;

			const EquipRule* rule = FindMatchingRule(Ref, NPC);
			if (rule) return rule->suffix;

			// [EquipSkillGroups]: below clause rules, above legacy faction/race.
			const StatGroupEntry* statGroup = FindMatchingStatGroup(Ref);
			if (statGroup) return statGroup->suffix;

			const char* fac = MatchLegacyFactionGroup(NPC);
			if (fac) return fac;

			if (NPC && NPC->race.race)
			{
				const char* rn = GetRaceFullName(NPC->race.race);
				int g = GetRaceGroup(rn);
				if (g >= 0) return std::to_string(g);
			}

			const char* cls = MatchLegacyClassGroup(NPC);
			if (cls) return cls;

			return std::string();
		}

		// ============================================================
		//  Asset suffix resolution
		// ============================================================

		enum AssetKind { kAsset_Texture, kAsset_Model, kAsset_EGT };

		static const char* kBodyComponentNames[16] = {
			"Head","Hair","UpperBody","LowerBody","Hand","Foot",
			"RightRing","LeftRing","Amulet","Weapon","BackWeapon","SideWeapon",
			"Quiver","Shield","Torch","Tail"
		};

		static const char* GetAssetRoot(AssetKind kind)
		{
			return (kind == kAsset_Texture) ? "Textures\\" : "Meshes\\";
		}

		static const char* GetOverrideFolderRoot(bool isHead)
		{
			return isHead ? "HeadAssetOverrides" : "BodyAssetOverrides";
		}

		// Normalize a path for file-existence checks: strip a leading root prefix if present.
		static std::string StripKnownRoot(const char* path, AssetKind kind)
		{
			std::string p(path);
			std::string root = GetAssetRoot(kind);
			if (p.size() >= root.size() && !_strnicmp(p.c_str(), root.c_str(), root.size()))
				p = p.substr(root.size());
			return p;
		}

		// Resolve the override path (relative, no root prefix) for an asset, or empty.
		// origRelPath - original asset path relative to its root (e.g. Characters\Imperial\HeadHuman.dds)
		// categorySuffix - rule suffix or null
		// gateStage - health gate stage or 0
		// NPC - the NPC base form
		// componentName - body part / head component name ("UpperBody", "Head", "Tongue", ...)
		// isHead - use HeadAssetOverrides folders (true) or BodyAssetOverrides (false)
		static std::string ResolveAssetOverride(const char* origRelPath, const char* categorySuffix,
			TESNPC* NPC, const char* componentName, bool isHead, AssetKind kind)
		{
			if (!origRelPath || !origRelPath[0] || !NPC) return std::string();

			std::string rel = StripKnownRoot(origRelPath, kind);
			size_t dot = rel.rfind('.');
			if (dot == std::string::npos) return std::string();
			std::string base = rel.substr(0, dot);
			std::string ext = rel.substr(dot);
			std::string root = GetAssetRoot(kind);

			const char* cat = (categorySuffix && categorySuffix[0]) ? categorySuffix : nullptr;

			// candidate override paths (relative to root), in priority order
			std::vector<std::string> candidates;

			if (cat)
			{
				candidates.push_back(base + "_" + cat + ext);					// direct category

				// per-race override folder: {Head|Body}AssetOverrides\PerRace\{M|F}\{Race}_{S}_{Component}.{ext}
				TESRace* race = NPC->race.race;
				const char* raceName = race ? GetRaceFullName(race) : nullptr;
				if (raceName && raceName[0])
				{
					const char* genderDir = NPC->actorBaseData.IsFemale() ? "F" : "M";
					std::string racePath = "Characters\\" + std::string(GetOverrideFolderRoot(isHead)) +
						"\\PerRace\\" + genderDir + "\\" + raceName + "_" + cat + "_" + componentName + ext;
					candidates.push_back(racePath);
				}

				// per-NPC override folder: ...\PerNPC\{Plugin}\{FormID:08X}_{S}_{Component}.{ext}
				if (g_dataHandler && *g_dataHandler)
				{
					UInt8 modIndex = NPC->GetModIndex();
					if (modIndex < 0xFF)	// 0xFF = savegame/dynamic form; modsByID[0xFF] is out of bounds
					{
						ModEntry::Data* plugin = (*g_dataHandler)->modsByID[modIndex];
						if (plugin && plugin->name[0])
						{
							char npcPath[MAX_PATH] = {0};
							sprintf_s(npcPath, "Characters\\%s\\PerNPC\\%s\\%08X_%s_%s%s",
								GetOverrideFolderRoot(isHead), plugin->name, NPC->refID & 0xFFFFFF,
								cat, componentName, ext.c_str());
							candidates.push_back(npcPath);
						}
					}
				}
				// Universal per-component fallback: ONE file serves every race / sex.
				//   Characters\{Head|Body}AssetOverrides\<suffix>_<Component>.<ext>
				// e.g. deadcode_Head.nif / deadcode_Head.dds under HeadAssetOverrides.
				candidates.push_back("Characters\\" + std::string(GetOverrideFolderRoot(isHead)) + "\\" +
					cat + "_" + componentName + ext);
			}

			for (auto& cand : candidates)
			{
				std::string full = root + cand;
				if (FileExists(full.c_str()))
					return cand;
			}
			return std::string();
		}

		// ============================================================

		// ============================================================
		//  INI parsing
		// ============================================================

		static const char* kINIPath = "Data\\OBSE\\Plugins\\BlockheadEquipSuffix.ini";

		static void ParseINI(void)
		{
			s_RaceGroups.clear();
			s_NPCGroups.clear();
			s_InvisibleNPCs.clear();
			s_Rules.clear();
			s_FactionGroups.clear();
			s_ClassGroups.clear();
			s_StatGroups.clear();
			s_HeadOverride = false;
			s_DynamicEnabled = false;
			s_DynamicIntervalMs = 250;
			s_DynamicHasWeather = false;
			s_DynamicHasLovers = false;
			FreeCachedModels();

			char sbuf[256] = {};
			if (GetPrivateProfileStringA("Settings", "Logging", "1", sbuf, sizeof(sbuf), kINIPath))
			{
				char* end = nullptr;
				long val = strtol(sbuf, &end, 10);
				s_LogEnabled = (end != sbuf && val != 0);
			}

			// Verbose body/head miss logging - authoring aid, off by default.
			if (GetPrivateProfileStringA("Settings", "DebugMisses", "0", sbuf, sizeof(sbuf), kINIPath))
			{
				char* end = nullptr;
				long val = strtol(sbuf, &end, 10);
				s_DebugMisses = (end != sbuf && val != 0);
			}

			// ---- [HeadOverride] ----
			if (GetPrivateProfileStringA("HeadOverride", "Enabled", "0", sbuf, sizeof(sbuf), kINIPath))
			{
				char* end = nullptr;
				long val = strtol(sbuf, &end, 10);
				s_HeadOverride = (end != sbuf && val != 0);
			}

			// ---- [Dynamic] ----
			if (GetPrivateProfileStringA("Dynamic", "Enabled", "0", sbuf, sizeof(sbuf), kINIPath))
			{
				char* end = nullptr;
				long val = strtol(sbuf, &end, 10);
				s_DynamicEnabled = (end != sbuf && val != 0);
			}
			if (GetPrivateProfileStringA("Dynamic", "IntervalMs", "250", sbuf, sizeof(sbuf), kINIPath))
			{
				char* end = nullptr;
				long val = strtol(sbuf, &end, 10);
				if (end != sbuf)
				{
					if (val < 50) val = 50;
					if (val > 5000) val = 5000;
					s_DynamicIntervalMs = (UInt32)val;
				}
			}

			if (s_LogEnabled)
			{
				s_LogFile = _fsopen("Data\\OBSE\\Plugins\\BlockheadEquipSuffix.log", "w", _SH_DENYWR);
				if (!s_LogFile)
				{
					char alt[MAX_PATH];
					sprintf_s(alt, "Data\\OBSE\\Plugins\\BlockheadEquipSuffix_%lu.log", GetCurrentProcessId());
					s_LogFile = _fsopen(alt, "w", _SH_DENYWR);
				}
			}

			Log("========================================");
			Log(" BlockheadEquipSuffix 0.1-alpha initialising");
			Log("========================================");

			char buffer[8192] = {};

			// [EquipRules]
			memset(buffer, 0, sizeof(buffer));
			if (GetPrivateProfileSectionA("EquipRules", buffer, sizeof(buffer), kINIPath))
			{
				char* p = buffer;
				while (*p)
				{
					std::string line(p); p += line.size() + 1;
					Trim(line);
					if (line.empty() || line[0] == ';') continue;

					size_t eq = line.find('=');
					if (eq == std::string::npos) continue;

					std::string suffix = line.substr(0, eq);
					Trim(suffix);
					if (suffix.empty()) continue;

					std::string clauseText = line.substr(eq + 1);
					EquipRule rule;
					rule.suffix = suffix;

					size_t s = 0;
					bool bad = false;
					while (s < clauseText.size())
					{
						size_t comma = clauseText.find(',', s);
						std::string cl = (comma == std::string::npos)
							? clauseText.substr(s) : clauseText.substr(s, comma - s);
						s = (comma == std::string::npos) ? clauseText.size() : comma + 1;

						Trim(cl);
						if (cl.empty()) continue;

						// `dynamic` is a rule flag, not a clause. Only rules carrying it enter
						// the live watcher; all other rules stay on the on-request path.
						if (!_stricmp(cl.c_str(), "dynamic"))
						{
							rule.isDynamic = true;
							continue;
						}

						RuleClause rc;
						if (!ParseClause(cl, rc)) { bad = true; break; }
						rule.clauses.push_back(rc);
					}

					if (!bad && !rule.clauses.empty())
					{
						if (rule.isDynamic)
						{
							bool watched = false;
							for (auto& rc : rule.clauses)
							{
								if (rc.type == RuleClause::kType_Weather) { s_DynamicHasWeather = true; watched = true; }
								if (rc.type == RuleClause::kType_Lovers)  { s_DynamicHasLovers = true;  watched = true; }
							}
							if (!watched)
								Log("[INI] EquipRules: '%s' is dynamic but has no lovers:/wtr: clause; watcher will ignore it", suffix.c_str());
						}
						s_Rules.push_back(rule);
						Log("[INI] EquipRules: '%s' (%zu clauses%s)", suffix.c_str(), rule.clauses.size(), rule.isDynamic ? ", dynamic" : "");
					}
					else
						Log("[INI] EquipRules: skipping invalid rule '%s'", suffix.c_str());
				}
			}

			// [EquipSkillGroups]
			memset(buffer, 0, sizeof(buffer));
			if (GetPrivateProfileSectionA("EquipSkillGroups", buffer, sizeof(buffer), kINIPath))
			{
				char* p = buffer;
				while (*p)
				{
					std::string line(p); p += line.size() + 1;
					Trim(line);
					if (line.empty() || line[0] == ';') continue;

					size_t eq = line.find('=');
					if (eq == std::string::npos) continue;

					std::string suffix = line.substr(0, eq);
					Trim(suffix);
					if (suffix.empty()) continue;

					std::string condText = line.substr(eq + 1);
					StatGroupEntry g;
					g.suffix = suffix;

					size_t s = 0;
					bool bad = false;
					while (s < condText.size())
					{
						size_t comma = condText.find(',', s);
						std::string cl = (comma == std::string::npos)
							? condText.substr(s) : condText.substr(s, comma - s);
						s = (comma == std::string::npos) ? condText.size() : comma + 1;

						Trim(cl);
						if (cl.empty()) continue;

						StatClause sc;
						if (!ParseStatClause(cl, sc)) { bad = true; break; }
						g.clauses.push_back(sc);
					}

					if (!bad && !g.clauses.empty())
					{
						s_StatGroups.push_back(g);
						Log("[INI] EquipSkillGroups: '%s' (%zu conditions)", suffix.c_str(), g.clauses.size());
					}
					else
						Log("[INI] EquipSkillGroups: skipping invalid group '%s'", suffix.c_str());
				}
			}

			// [EquipFactionGroups]
			memset(buffer, 0, sizeof(buffer));
			if (GetPrivateProfileSectionA("EquipFactionGroups", buffer, sizeof(buffer), kINIPath))
			{
				char* p = buffer;
				while (*p)
				{
					std::string line(p); p += line.size() + 1;
					Trim(line);
					if (line.empty() || line[0] == ';') continue;

					size_t eq = line.find('=');
					if (eq == std::string::npos) continue;

					std::string suffix = line.substr(0, eq);
					std::string ids = line.substr(eq + 1);
					Trim(suffix);
					if (suffix.empty()) continue;

					FormIdGroupEntry g;
					g.suffix = suffix;

					size_t s = 0;
					while (s < ids.size())
					{
						size_t comma = ids.find(',', s);
						std::string idStr = (comma == std::string::npos)
							? ids.substr(s) : ids.substr(s, comma - s);
						s = (comma == std::string::npos) ? ids.size() : comma + 1;

						Trim(idStr);
						if (idStr.empty() || !IsHexToken(idStr)) continue;
						g.formIDs.push_back(ParseHex(idStr));
					}

					if (!g.formIDs.empty())
						s_FactionGroups.push_back(g);
				}
			}

			// [EquipClassGroups]
			memset(buffer, 0, sizeof(buffer));
			if (GetPrivateProfileSectionA("EquipClassGroups", buffer, sizeof(buffer), kINIPath))
			{
				char* p = buffer;
				while (*p)
				{
					std::string line(p); p += line.size() + 1;
					Trim(line);
					if (line.empty() || line[0] == ';') continue;

					size_t eq = line.find('=');
					if (eq == std::string::npos) continue;

					std::string suffix = line.substr(0, eq);
					std::string ids = line.substr(eq + 1);
					Trim(suffix);
					if (suffix.empty()) continue;

					FormIdGroupEntry g;
					g.suffix = suffix;

					size_t s = 0;
					while (s < ids.size())
					{
						size_t comma = ids.find(',', s);
						std::string idStr = (comma == std::string::npos)
							? ids.substr(s) : ids.substr(s, comma - s);
						s = (comma == std::string::npos) ? ids.size() : comma + 1;

						Trim(idStr);
						if (idStr.empty() || !IsHexToken(idStr)) continue;
						g.formIDs.push_back(ParseHex(idStr));
					}

					if (!g.formIDs.empty())
						s_ClassGroups.push_back(g);
				}
			}

			// [EquipRaceGroups]
			memset(buffer, 0, sizeof(buffer));
			if (GetPrivateProfileSectionA("EquipRaceGroups", buffer, sizeof(buffer), kINIPath))
			{
				char* p = buffer;
				while (*p)
				{
					std::string line(p); p += line.size() + 1;
					size_t eq = line.find('=');
					if (eq == std::string::npos) continue;

					std::string groupStr = line.substr(0, eq);
					std::string races = line.substr(eq + 1);

					Trim(groupStr);
					char* end = nullptr;
					long groupNum = strtol(groupStr.c_str(), &end, 10);
					if (end == groupStr.c_str() || groupNum < 0) continue;

					size_t s = 0;
					while (s < races.size())
					{
						size_t comma = races.find(',', s);
						std::string race = (comma == std::string::npos)
							? races.substr(s) : races.substr(s, comma - s);
						s = (comma == std::string::npos) ? races.size() : comma + 1;

						Trim(race);
						if (race.empty()) continue;

						Lowercase(race);
						s_RaceGroups[race] = (int)groupNum;
					}
				}
			}

			// [EquipNPCGroups]
			memset(buffer, 0, sizeof(buffer));
			if (GetPrivateProfileSectionA("EquipNPCGroups", buffer, sizeof(buffer), kINIPath))
			{
				char* p = buffer;
				while (*p)
				{
					std::string line(p); p += line.size() + 1;
					size_t eq = line.find('=');
					if (eq == std::string::npos) continue;

					std::string alias = line.substr(0, eq);
					std::string ids = line.substr(eq + 1);

					Trim(alias);
					if (alias.empty()) continue;

					size_t s = 0;
					while (s < ids.size())
					{
						size_t comma = ids.find(',', s);
						std::string idStr = (comma == std::string::npos)
							? ids.substr(s) : ids.substr(s, comma - s);
						s = (comma == std::string::npos) ? ids.size() : comma + 1;

						Trim(idStr);
						if (idStr.empty()) continue;

						UInt32 fid = 0;
						if (sscanf_s(idStr.c_str(), "%x", &fid) == 1 && fid)
							s_NPCGroups[alias].push_back(fid);
					}
				}
			}

			// [EquipInvisible]
			memset(buffer, 0, sizeof(buffer));
			if (GetPrivateProfileSectionA("EquipInvisible", buffer, sizeof(buffer), kINIPath))
			{
				static const struct { const char* name; UInt32 id; } kSlotNames[] = {
					{ "Head",0 },{ "Hair",1 },{ "UpperBody",2 },{ "LowerBody",3 },
					{ "Hand",4 },{ "Foot",5 },{ "RightRing",6 },{ "LeftRing",7 },
					{ "Amulet",8 },{ "Weapon",9 },{ "BackWeapon",10 },{ "SideWeapon",11 },
					{ "Quiver",12 },{ "Shield",13 },{ "Torch",14 },{ "Tail",15 },
				};
				constexpr size_t kNumSlots = sizeof(kSlotNames) / sizeof(kSlotNames[0]);

				char* p = buffer;
				while (*p)
				{
					std::string line(p); p += line.size() + 1;
					Trim(line);
					if (line.empty()) continue;

					size_t eq = line.find('=');
					std::string idPart = (eq == std::string::npos) ? line : line.substr(0, eq);
					Trim(idPart);

					UInt32 fid = 0;
					if (sscanf_s(idPart.c_str(), "%x", &fid) != 1 || !fid) continue;
					fid &= 0xFFFFFF;

					if (eq == std::string::npos)
					{
						s_InvisibleNPCs[fid] = {};
					}
					else
					{
						std::string slots = line.substr(eq + 1);
						std::vector<UInt32> visible;
						size_t s = 0;
						while (s < slots.size())
						{
							size_t comma = slots.find(',', s);
							std::string slotName = (comma == std::string::npos)
								? slots.substr(s) : slots.substr(s, comma - s);
							s = (comma == std::string::npos) ? slots.size() : comma + 1;

							Trim(slotName);
							if (slotName.empty()) continue;

							for (size_t i = 0; i < kNumSlots; i++)
							{
								if (!_stricmp(slotName.c_str(), kSlotNames[i].name))
								{
									visible.push_back(kSlotNames[i].id);
									break;
								}
							}
						}
						s_InvisibleNPCs[fid] = visible;
					}
				}
			}

			Log("[INI] %zu rules, %zu skill-groups, %zu faction-groups, %zu class-groups, "
				"%zu race-groups, %zu NPC-groups, %zu invisible, logging=%s",
				s_Rules.size(), s_StatGroups.size(), s_FactionGroups.size(), s_ClassGroups.size(),
				s_RaceGroups.size(), s_NPCGroups.size(),
				s_InvisibleNPCs.size(), s_LogEnabled ? "ON" : "OFF");
			Log("[INI] HeadOverride=%s", s_HeadOverride ? "ON" : "OFF");
			Log("[INI] Dynamic=%s interval=%ums weatherWatch=%s loversWatch=%s",
				s_DynamicEnabled ? "ON" : "OFF", s_DynamicIntervalMs,
				s_DynamicHasWeather ? "yes" : "no", s_DynamicHasLovers ? "yes" : "no");
			if (s_LogFile) fflush(s_LogFile);
		}

		static void Clear(void)
		{
			s_RaceGroups.clear();
			s_NPCGroups.clear();
			s_InvisibleNPCs.clear();
			s_Rules.clear();
			s_FactionGroups.clear();
			s_ClassGroups.clear();
			s_StatGroups.clear();
			FreeCachedModels();

			if (s_LogFile)
			{
				Log("BlockheadEquipSuffix 0.1-alpha shutting down.");
				fclose(s_LogFile);
				s_LogFile = nullptr;
			}
		}
}

using namespace EquipSuffix;
		//  Cached TESModel helper (body model / EGT overrides)
		// ============================================================

		static TESModel* GetCachedModel(const std::string& overrideRel, TESModel* src)
		{
			std::string key = overrideRel;
			Lowercase(key);
			auto it = s_ModelCache.find(key);
			if (it != s_ModelCache.end())
				return it->second;

			TESModel* ov = NewModel();
			if (!ov) return nullptr;
			if (!overrideRel.empty())
				ov->nifPath.Set(overrideRel.c_str());
			s_ModelCache[key] = ov;
			return ov;
		}

		// Fresh clones for head facegen overrides - NOT cached. The facegen
		// parameter object's destructor releases them (Blockhead hooks that
		// destructor and calls the TESModel destructor on every entry).
		static TESModel* CloneModelWithPath(TESModel* src, const char* path)
		{
			TESModel* m = NewModel();
			if (!m) return nullptr;
			if (path && path[0])
				m->nifPath.Set(path);
			return m;
		}

		static TESTexture* CloneTextureWithPath(TESTexture* src, const char* path)
		{
			TESTexture* t = NewTexture();
			if (!t) return nullptr;
			if (path && path[0])
				t->ddsPath.Set(path);
			return t;
		}

		// ============================================================
		//  Head facegen overrides
		// ============================================================

		static void ApplyHeadOverrides(TESRace* Race, TESNPC* NPC, FaceGenHeadParameters* Params)
		{
			TESObjectREFR* actorRef = BodyActorRefFor(NPC);
			std::string cat = ResolveCategorySuffix(actorRef, NPC);
			const char* catPtr = cat.empty() ? nullptr : cat.c_str();

			if (!catPtr)
			{
				if (s_DebugMisses)
					Log("[Head] no suffix for NPC=%08X (actor ref %s)", NPC->refID, actorRef ? "ok" : "null");
				return;
			}

			if (s_DebugMisses)
				Log("[Head] apply NPC=%08X cat='%s' models=%u textures=%u",
					NPC->refID, catPtr, (unsigned)Params->models.firstFreeEntry, (unsigned)Params->textures.firstFreeEntry);

			// Bounds-harden the facegen component arrays: only touch components
			// the game actually filled, and never beyond kFaceGenData__END.
			// firstFreeEntry is the next insertion index (the game fills 0..8);
			// this is the same bound CreateFaceGenHead uses.
			UInt32 modelCount = Params->models.firstFreeEntry;
			UInt32 textureCount = Params->textures.firstFreeEntry;
			if (modelCount > 9) modelCount = 9;
			if (textureCount > 9) textureCount = 9;

			TESModel** modelData = (TESModel**)Params->models.data;
			TESTexture** textureData = (TESTexture**)Params->textures.data;
			bool anyChanged = false;

			if (s_DebugMisses && modelCount > 0 && modelData && modelData[0] && modelData[0]->nifPath.m_data)
				Log("[Head] base Head model path: %s", modelData[0]->nifPath.m_data);

			for (UInt32 i = 0; i < modelCount; i++)
			{
				const char* comp = kHeadComponentNames[i];
				if (!modelData || !modelData[i]) continue;

				TESModel* m = modelData[i];
				const char* p = m->nifPath.m_data;
				if (p && p[0])
				{
					std::string ovr = ResolveAssetOverride(p, catPtr, NPC, comp, true, kAsset_Model);
					if (!ovr.empty())
					{
						TESModel* nm = CloneModelWithPath(m, ovr.c_str());
						if (nm)
						{
							modelData[i] = nm;
							// The renderer attaches eyes from these two pointers,
							// not from models[7]/models[8] (CreateFaceGenHead skips
							// parts 7 and 8). Blockhead does the same swap.
							if (i == FaceGenHeadParameters::kFaceGenData_EyesLeft)
								Params->eyeLeft = nm;
							else if (i == FaceGenHeadParameters::kFaceGenData_EyesRight)
								Params->eyeRight = nm;
							Log("[Head] model[%u] %s -> %s", i, comp, ovr.c_str());
							anyChanged = true;
						}
					}
				}
			}

			// eyes have no head textures
			for (UInt32 i = 0; i < textureCount; i++)
			{
				const char* comp = kHeadComponentNames[i];
				if (i == FaceGenHeadParameters::kFaceGenData_EyesLeft ||
					i == FaceGenHeadParameters::kFaceGenData_EyesRight)
					continue;

				if (!textureData || !textureData[i]) continue;

				TESTexture* t = textureData[i];
				const char* p = t->ddsPath.m_data;
				if (p && p[0])
				{
					std::string ovr = ResolveAssetOverride(p, catPtr, NPC, comp, true, kAsset_Texture);
					if (!ovr.empty())
					{
						TESTexture* nt = CloneTextureWithPath(t, ovr.c_str());
						if (nt)
						{
							textureData[i] = nt;
							Log("[Head] texture[%u] %s -> %s", i, comp, ovr.c_str());
							anyChanged = true;
						}
					}
				}
			}

			if (s_DebugMisses && !anyChanged)
				Log("[Head] suffix '%s' matched but no head override file found", catPtr);
		}

		// ============================================================
		//  Chain helpers (call Blockhead's inner handlers)
		// ============================================================

		typedef void (__cdecl *BodyTextureFn)(TESRace*, UInt8, TESNPC*, BSStringT*, const char*, const char*);
		typedef TESModel* (__stdcall *BodyModelFn)(TESNPC*, TESRace*, UInt32, UInt32);
		typedef TESModel* (__stdcall *BodyEGTFn)(TESNPC*, UInt32, TESModel*);

		static void ChainBodyTexture(TESRace* Race, UInt8 BodyPart, TESNPC* NPC, BSStringT* OutTexPath, const char* Format, const char* OrgTexPath)
		{
			if (g_BlockheadTexInner)
				((BodyTextureFn)g_BlockheadTexInner)(Race, BodyPart, NPC, OutTexPath, Format, OrgTexPath);
		}

		static TESModel* ChainBodyModel(TESNPC* NPC, TESRace* Race, UInt32 Gender, UInt32 BodyPart)
		{
			if (g_BlockheadModelInner)
				return ((BodyModelFn)g_BlockheadModelInner)(NPC, Race, Gender, BodyPart);
			return ThisStdCallRetn<TESModel*, TESRace, UInt32, UInt32>(kBodyModelGetFn, Race, Gender, BodyPart);
		}

		static TESModel* ChainBodyEGT(TESNPC* NPC, UInt32 BodyPart, TESModel* Original)
		{
			if (g_BlockheadEGTInner)
				return ((BodyEGTFn)g_BlockheadEGTInner)(NPC, BodyPart, Original);
			return Original;
		}

		// ============================================================
		//  Body asset handlers
		// ============================================================

		static void __cdecl BBSBodyTextureHandler(TESRace* Race, UInt8 BodyPart, TESNPC* NPC, BSStringT* OutTexPath, const char* Format, const char* OrgTexPath)
		{
			const char* src = (OrgTexPath && OrgTexPath[0]) ? OrgTexPath : (OutTexPath ? OutTexPath->m_data : nullptr);
			if (!src || !src[0] || !NPC || !OutTexPath)
			{
				ChainBodyTexture(Race, BodyPart, NPC, OutTexPath, Format, OrgTexPath);
				return;
			}

			{
				std::string cat = ResolveCategorySuffix(BodyActorRefFor(NPC), NPC);
				if (cat.empty())
				{
					ChainBodyTexture(Race, BodyPart, NPC, OutTexPath, Format, OrgTexPath);
					return;
				}
				const char* comp = (BodyPart < 16) ? kBodyComponentNames[BodyPart] : "Unknown";
				std::string ovr = ResolveAssetOverride(src, cat.c_str(),
					NPC, comp, false, kAsset_Texture);
				if (!ovr.empty())
				{
					std::string full = "Textures\\" + ovr;
					OutTexPath->Set(full.c_str());
					Log("[BodyTex] part %d %s -> %s", BodyPart, comp, full.c_str());
					return;
				}

				else if (s_DebugMisses)
				{
					static std::unordered_set<std::string> s_missed;
					std::string key = std::string(src) + "|" + cat;
					if (s_missed.insert(key).second)
						Log("[BodyTex] miss  part %d %s  base=%s  suffix=%s",
							BodyPart, comp, src, cat.c_str());
				}
			}

			ChainBodyTexture(Race, BodyPart, NPC, OutTexPath, Format, OrgTexPath);
		}

		static TESModel* __stdcall BBSBodyModelHandler(TESNPC* NPC, TESRace* Race, UInt32 Gender, UInt32 BodyPart)
		{
			if (!NPC || !Race)
				return ChainBodyModel(NPC, Race, Gender, BodyPart);

			if (g_dynRebuildActive)
				Log("[Dynamic] bodyhandler part=%d NPC=%08X Race=%08X refForNPC=%08X active=%d",
					BodyPart, NPC->refID, Race->refID, BodyActorRefFor(NPC), g_bodyModelAHookActive);

			if (g_bodyModelAHookActive)
			{
				RecordBodyActorRef(NPC, g_bodyActorRef);
				// slot order is {2,3,4,5,15}; 15 is the last InitNaked call.
				if (BodyPart == 15)
					MaybeRefreshDeadHead(NPC);
			}

			{
				TESModel* original = ThisStdCallRetn<TESModel*, TESRace, UInt32, UInt32>(kBodyModelGetFn, Race, Gender, BodyPart);
				if (original && original->nifPath.m_data && original->nifPath.m_data[0])
				{
					std::string cat = ResolveCategorySuffix(BodyActorRefFor(NPC), NPC);
					if (g_dynRebuildActive)
						Log("[Dynamic] bodyhandler part=%d cat='%s' base=%s", BodyPart, cat.c_str(),
							original->nifPath.m_data ? original->nifPath.m_data : "(null)");
					if (!cat.empty())
					{
						const char* comp = (BodyPart < 16) ? kBodyComponentNames[BodyPart] : "Unknown";
						std::string ovr = ResolveAssetOverride(original->nifPath.m_data,
							cat.c_str(), NPC, comp, false, kAsset_Model);
						if (!ovr.empty())
						{
							TESModel* m = GetCachedModel(ovr, original);
							if (m)
							{
								Log("[BodyMesh] part %d %s -> %s", BodyPart, comp, ovr.c_str());
								return m;
							}
						}
						else if (s_DebugMisses)
						{
							// One line per distinct asset+suffix so a missing file is
							// visible instead of silently falling back to vanilla.
							static std::unordered_set<std::string> s_missed;
							std::string key = std::string(original->nifPath.m_data) + "|" + cat;
							if (s_missed.insert(key).second)
								Log("[BodyMesh] miss  part %d %s  base=%s  suffix=%s",
									BodyPart, comp, original->nifPath.m_data, cat.c_str());
						}
					}
				}
			}

			return ChainBodyModel(NPC, Race, Gender, BodyPart);
		}

		static TESModel* __stdcall BBSBodyEGTHandler(TESNPC* NPC, UInt32 BodyPart, TESModel* Original)
		{
			if (!NPC || !Original || !Original->nifPath.m_data || !Original->nifPath.m_data[0])
				return ChainBodyEGT(NPC, BodyPart, Original);

			{
				std::string cat = ResolveCategorySuffix(BodyActorRefFor(NPC), NPC);
				if (!cat.empty())
				{
					const char* comp = (BodyPart < 16) ? kBodyComponentNames[BodyPart] : "Unknown";
					std::string ovr = ResolveAssetOverride(Original->nifPath.m_data,
						cat.c_str(), NPC, comp, false, kAsset_EGT);
					if (!ovr.empty())
					{
						TESModel* m = GetCachedModel(ovr, Original);
						if (m)
						{
							Log("[BodyEGT] part %d %s -> %s", BodyPart, comp, ovr.c_str());
							return m;
						}
					}
				}
			}

			return ChainBodyEGT(NPC, BodyPart, Original);
		}

		// ============================================================
		//  Entry-detour handlers
		// ============================================================

		static void __stdcall DoHeadFaceGen(TESRace* Race, TESNPC* NPC, FaceGenHeadParameters* Params)
		{
			if (g_HeadFaceGenTrampoline)
			{
				typedef void (__fastcall *OrigFn)(TESRace*, void*, TESNPC*, FaceGenHeadParameters*);
				((OrigFn)g_HeadFaceGenTrampoline)(Race, nullptr, NPC, Params);
			}

			if (!Race || !NPC || !Params) return;

			if (s_DebugMisses)
				Log("[Head] detour NPC=%08X race=%08X params=%p headOverride=%d",
					NPC->refID, Race->refID, Params, s_HeadOverride ? 1 : 0);

			// Head overrides are opt-in. When disabled the detour is a pure
			// passthrough - the trampoline already ran the original facegen.
			if (!s_HeadOverride) return;

			__try
			{
				ApplyHeadOverrides(Race, NPC, Params);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				Log("[Head] exception during facegen override");
			}
		}

// ============================================================
//  Equipment suffix hook
// ============================================================

static void ChainEquip(ActorBodyModelData* ModelData, TESForm* ModelSource, TESModel* Model, int BodyPart)
{
	if (g_BlockheadEquipInner)
	{
		typedef void (__stdcall *EquipFn)(ActorBodyModelData*, TESForm*, TESModel*, int);
		((EquipFn)g_BlockheadEquipInner)(ModelData, ModelSource, Model, BodyPart);
	}
}

static bool TryApplyEquipSuffix(const std::string& base, const std::string& ext,
	const char* suffix, const char* suffixDesc, TESModel* Model,
	ActorBodyModelData* ModelData, TESForm* ModelSource, int BodyPart,
	std::string& outAppliedPath)
{
	if (!suffix) return false;

	std::string suffixedPath = base + '_' + suffix + ext;
	Log("  %s suffix \"%s\"  ->  %s", suffixDesc, suffix, suffixedPath.c_str());

	std::string fullPath = "Data\\Meshes\\" + suffixedPath;
	if (FileExists(fullPath.c_str()))
	{
		Log("  File check: %s  ->  FOUND", fullPath.c_str());
		ApplyTESModel(suffixedPath, Model, ModelData, ModelSource, BodyPart);
		outAppliedPath = suffixedPath;
		return true;
	}
	Log("  File check: %s  ->  not found", fullPath.c_str());
	return false;
}

static void DynamicEnsureInstalled(void);

static void __stdcall SuffixHandler(ActorBodyModelData* ModelData, TESForm* ModelSource,
									 TESModel* Model, int BodyPart)
{
	// First equipment resolution happens after xOBSE finished OBSE_Initialize (and
	// installed its main-loop hook), so this is where a deferred chain can land.
	DynamicEnsureInstalled();

	if (!ModelSource || !ModelData)
	{
		ChainEquip(ModelData, ModelSource, Model, BodyPart);
		return;
	}

	// Lovers (and the rest of the series) force-equips non-playable marker
	// clothing - xLoversPkrDummyEquip and friends - to drive slot state. Those
	// are engine plumbing, not gear: never try to suffix them.
	const char* srcEditorID = ModelSource->GetEditorID();
	if (LoversAvailable() && srcEditorID && !_strnicmp(srcEditorID, "xLovers", 7))
	{
		ChainEquip(ModelData, ModelSource, Model, BodyPart);
		return;
	}

	TESObjectREFR* Ref = ModelData->parentRef;
	if (!Ref || !Ref->baseForm || Ref->baseForm->typeID != kFormType_NPC)
	{
		ChainEquip(ModelData, ModelSource, Model, BodyPart);
		return;
	}

	TESNPC* NPC = OBLIVION_CAST(Ref->baseForm, TESForm, TESNPC);
	TESBipedModelForm* Biped = OBLIVION_CAST(ModelSource, TESForm, TESBipedModelForm);
	if (!NPC || !Biped)
	{
		ChainEquip(ModelData, ModelSource, Model, BodyPart);
		return;
	}

	Log("[Suffix] NPC=%08X  BodyPart=%d  Item=%s (%08X)",
		NPC->refID, BodyPart,
		ModelSource->GetEditorID() ? ModelSource->GetEditorID() : "?",
		ModelSource->refID);
	LogIndent();

	if (BodyPart == -1)
	{
		unsigned long index;
		if (_BitScanForward(&index, Biped->partMask))
			BodyPart = (int)index;
	}

	const char* srcPath = Model->nifPath.m_data;
	if (!srcPath || !srcPath[0])
	{
		Log("Source model path empty, chaining");
		LogOutdent();
		ChainEquip(ModelData, ModelSource, Model, BodyPart);
		return;
	}

	Log("Source path: %s", srcPath);

	std::string_view srcView(srcPath);
	size_t dot = srcView.rfind('.');
	if (dot == std::string_view::npos)
	{
		Log("No extension in source path, chaining");
		LogOutdent();
		ChainEquip(ModelData, ModelSource, Model, BodyPart);
		return;
	}

	std::string base(srcView.substr(0, dot));
	std::string ext(srcView.substr(dot));
	bool applied = false;
	std::string appliedPath;
	std::string appliedSuffix;

	// 1. invis -- slot hiding
	const std::vector<UInt32>* visibleSlots = GetInvisibleVisibleSlots(NPC->refID);
	if (visibleSlots && BodyPart >= 0)
	{
		bool slotVisible = false;
		for (auto v : *visibleSlots)
			if ((UInt32)BodyPart == v) { slotVisible = true; break; }

		if (!slotVisible)
		{
			Log("NPC %08X slot %d hidden (visible slots:", NPC->refID, BodyPart);
			for (auto v : *visibleSlots)
				Log(" %d", v);
			Log(")");

			ApplyTESModel("_invisible.nif", Model, ModelData, ModelSource, BodyPart);
			LogOutdent();
			return;
		}
		else
			Log("NPC %08X slot %d visible -- proceeding normally", NPC->refID, BodyPart);
	}

	// 2. NPC specific
	const char* npcSuffix = GetNPCSuffix(NPC->refID);
	if (npcSuffix)
	{
		if (TryApplyEquipSuffix(base, ext, npcSuffix, "NPC", Model, ModelData, ModelSource, BodyPart, appliedPath))
		{
			applied = true;
			appliedSuffix = npcSuffix;
		}
	}

	// 3. [EquipRules]
	if (!applied)
	{
		const EquipRule* rule = FindMatchingRule(Ref, NPC);
		if (rule)
		{
			Log("  Rule '%s' matched (%zu clauses)", rule->suffix.c_str(), rule->clauses.size());
			if (TryApplyEquipSuffix(base, ext, rule->suffix.c_str(), "Rule", Model, ModelData, ModelSource, BodyPart, appliedPath))
			{
				applied = true;
				appliedSuffix = rule->suffix;
			}
		}
	}

	// 4. [EquipSkillGroups] -- skill/stat threshold groups (below rules, above faction/race)
	if (!applied)
	{
		const StatGroupEntry* statGroup = FindMatchingStatGroup(Ref);
		if (statGroup)
		{
			Log("  Skill/stat group '%s' matched", statGroup->suffix.c_str());
			if (TryApplyEquipSuffix(base, ext, statGroup->suffix.c_str(), "SkillGroup", Model, ModelData, ModelSource, BodyPart, appliedPath))
			{
				applied = true;
				appliedSuffix = statGroup->suffix;
			}
		}
	}

	// 5. legacy faction groups
	if (!applied)
	{
		const char* facSuffix = MatchLegacyFactionGroup(NPC);
		if (facSuffix)
		{
			Log("  Legacy faction group '%s' matched", facSuffix);
			if (TryApplyEquipSuffix(base, ext, facSuffix, "FactionGroup", Model, ModelData, ModelSource, BodyPart, appliedPath))
			{
				applied = true;
				appliedSuffix = facSuffix;
			}
		}
	}

	// 6. legacy race groups
	if (!applied)
	{
		TESRace* Race = NPC->race.race;
		const char* raceName = nullptr;

		if (Race)
		{
			TESFullName* fn = Race->GetFullName();
			if (fn && fn->name.m_data)
				raceName = fn->name.m_data;
		}

		if (Race && raceName)
		{
			Log("Race: %s (%08X)  Female=%d", raceName, Race->refID, NPC->actorBaseData.IsFemale());

			int group = GetRaceGroup(raceName);
			if (group >= 0)
			{
				std::string raceSuffix = std::to_string(group);
				if (TryApplyEquipSuffix(base, ext, raceSuffix.c_str(), "RaceGroup", Model, ModelData, ModelSource, BodyPart, appliedPath))
				{
					applied = true;
					appliedSuffix = raceSuffix;
				}
			}
			else
				Log("Race \"%s\" not in any group", raceName);
		}
	}

	// 7. legacy class groups
	if (!applied)
	{
		const char* clsSuffix = MatchLegacyClassGroup(NPC);
		if (clsSuffix)
		{
			Log("  Legacy class group '%s' matched", clsSuffix);
			if (TryApplyEquipSuffix(base, ext, clsSuffix, "ClassGroup", Model, ModelData, ModelSource, BodyPart, appliedPath))
			{
				applied = true;
				appliedSuffix = clsSuffix;
			}
		}
	}

	if (applied)
	{
		Log("OVERRIDE APPLIED  BodyPart=%d  ->  %s", BodyPart, appliedPath.c_str());
		LogOutdent();
		return;
	}

	LogOutdent();
	Log("[Suffix] Chaining to downstream handler...");
	ChainEquip(ModelData, ModelSource, Model, BodyPart);
}

// ============================================================
//  Dynamic mode v1 -- opt-in live watcher for marked rules
// ============================================================
// A rule carrying the trailing `dynamic` token is re-evaluated on a coarse
// timer. Only the scopes its rules actually need are read:
//   * wtr:    current weather, PLAYER ONLY (others catch up on equip/load)
//   * lovers: the two Lovers participants' marker state
// When a snapshot changes we re-run the normal SuffixHandler for the actor's
// currently equipped armor/clothing, using the item's original biped model
// path. Applying still goes through Blockhead's normal equipment path.
//
// The tick is chained onto xOBSE's main-loop hook: xOBSE patches 0x40F19D
// with a jmp to its own stub; we save that target, replace the jmp with ours,
// and our stub calls DynamicFrameTick (throttled) then jumps to xOBSE's stub.
// No extra engine hook address is consumed.

struct DynamicLoversState
{
	UInt32	refID;
	SInt32	scene, off, def, pos, group, stage;
	DynamicLoversState() : refID(0), scene(0), off(0), def(0), pos(0), group(0), stage(0) {}
	bool operator==(const DynamicLoversState& o) const
	{
		return refID == o.refID && scene == o.scene && off == o.off && def == o.def &&
			pos == o.pos && group == o.group && stage == o.stage;
	}
	bool operator!=(const DynamicLoversState& o) const { return !(*this == o); }
};

static constexpr UInt32 kActorGetSkinInfoFn = 0x006600D0; // Actor::GetSkinInfoByPerspective(bool)
static constexpr UInt32 kTESNPCReplaceRefModel = 0x00526DB0; // TESNPC::ReplaceRefModel(TESObjectREFR*)
static constexpr UInt32 kMainLoopPatchAddr   = 0x0040F19D; // xOBSE main-loop hook patch site
static void* g_dynOldMainLoopHook = nullptr;
static bool  g_dynHookInstalled = false;
static bool  g_dynWeatherInit = false;
static TESWeather* g_dynLastWeather = nullptr;
static bool  g_dynLoversInit = false;
static DynamicLoversState g_dynLastLovers[2];
static bool  g_dynInTick = false;
static DWORD g_dynLastFrameTick = 0;
static std::unordered_map<UInt32, DynamicLoversState> g_dynSeenState;

static void ReadDynamicLoversState(TESObjectREFR* ref, DynamicLoversState& out)
{
	out = DynamicLoversState();
	if (!ref) return;
	out.refID = ref->refID;
	out.scene = CountInventoryItem(ref, kLoversIdentifier);
	out.off   = CountInventoryItem(ref, kLoversOff);
	out.def   = CountInventoryItem(ref, kLoversDef);
	out.pos   = CountInventoryItem(ref, kLoversSPosM);
	out.group = CountInventoryItem(ref, kLoversSPosGroupM);
	out.stage = CountInventoryItem(ref, kLoversStageM);
}

// Rebuild one actor after a watched state change. TESNPC::ReplaceRefModel is
// the engine's canonical full rebuild: InitNaked (re-resolves race body parts,
// so knowledge of dynamic female LowerBody comes through here) -> InitWorn
// (re-equips every worn item through our equipment hook) -> LoadBipedParts
// (replaces the actual NiNode clones). It handles the player's two bipeds too.
// This supersedes the old equipment-only refresh, which changed the BipedAnim
// slot pointers without loading the new nodes.
static void DynamicRefreshActor(TESObjectREFR* ref, const char* reason)
{
	if (!ref || !ref->IsActor() || !ref->baseForm || ref->baseForm->typeID != kFormType_NPC)
		return;
	TESNPC* npc = OBLIVION_CAST(ref->baseForm, TESForm, TESNPC);
	if (!npc) return;

	Log("[Dynamic] rebuild (%s) ref=%08X npc=%08X race=%08X", reason, ref->refID, npc->refID,
		npc->race.race ? npc->race.race->refID : 0);
	g_dynRebuildActive = true;
	__try
	{
		ThisStdCall<void>(kTESNPCReplaceRefModel, npc, ref);
		Log("[Dynamic] rebuild done (%s) ref=%08X", reason, ref->refID);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		Log("[Dynamic] rebuild raised exception (%s) ref=%08X", reason, ref->refID);
	}
	g_dynRebuildActive = false;
}

// Discover Lovers participants without waiting for an equipment event. This is
// what lets an NPC partner be watched: walk the player's current cell object
// list, pick actor refs whose xLoversPkrIdentifier marker count is > 0, and add
// their refIDs to the same polling set used for the player. Throttled to 0.5 s
// because it is a full cell walk.
static void DynamicScanLoversCell(void)
{
	if (!g_thePlayer || !*g_thePlayer) return;
	TESObjectREFR* player = *g_thePlayer;
	TESObjectCELL* cell = player->parentCell;
	if (!cell) return;

	__try
	{
		for (TESObjectCELL::ObjectListEntry* e = &cell->objectList; e; e = e->next)
		{
			TESObjectREFR* r = e->refr;
			if (!r || !r->baseForm || r->baseForm->typeID != kFormType_NPC) continue;
			if (r != player && !r->niNode) continue;
			if (CountInventoryItem(r, kLoversIdentifier) <= 0) continue;
			if (g_loversSeenRefs.insert(r->refID).second)
				Log("[Dynamic] lovers cell-scan found ref=%08X npc=%08X",
					r->refID, ((TESNPC*)r->baseForm)->refID);
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		Log("[Dynamic] lovers cell-scan raised exception");
	}
}

static void DynamicTick(void)
{
	if (!s_DynamicEnabled) return;

	// Do not touch game state until the player is actually in a cell
	// (main menu / mid-load). The player's niNode can legitimately be null in
	// first person, so parentCell is the loaded check here.
	TESObjectREFR* player = (g_thePlayer && *g_thePlayer) ? *g_thePlayer : nullptr;
	if (!player || !player->parentCell) return;

	if (s_DynamicHasWeather)
	{
		TESWeather* w = GetCurrentWeather();
		if (!g_dynWeatherInit)
		{
			g_dynWeatherInit = true;
			g_dynLastWeather = w;
		}
		else if (w != g_dynLastWeather)
		{
			g_dynLastWeather = w;
			Log("[Dynamic] weather changed -> refresh player");
			DynamicRefreshActor(player, "weather");
		}
	}

	if (s_DynamicHasLovers && LoversAvailable())
	{
		TESObjectREFR* off = GetLoversRefVar("offence");
		TESObjectREFR* def = GetLoversRefVar("deffence");
		DynamicLoversState nowOff, nowDef;
		ReadDynamicLoversState(off, nowOff);
		ReadDynamicLoversState(def, nowDef);
		if (!g_dynLoversInit)
		{
			g_dynLoversInit = true;
			g_dynLastLovers[0] = nowOff;
			g_dynLastLovers[1] = nowDef;
			Log("[Dynamic] lovers baseline: off=%08X def=%08X",
				off ? off->refID : 0, def ? def->refID : 0);
		}
		else if (nowOff != g_dynLastLovers[0] || nowDef != g_dynLastLovers[1])
		{
			const UInt32 oldRefID0 = g_dynLastLovers[0].refID;
			const UInt32 oldRefID1 = g_dynLastLovers[1].refID;
			g_dynLastLovers[0] = nowOff;
			g_dynLastLovers[1] = nowDef;
			Log("[Dynamic] lovers state changed -> refresh off=%08X def=%08X",
				off ? off->refID : 0, def ? def->refID : 0);
			if (off) DynamicRefreshActor(off, "lovers");
			if (def && def != off) DynamicRefreshActor(def, "lovers");

			// When a scene ends, the framework may clear the quest refs before
			// our next tick. Resolve the previous participants by refID and
			// rebuild them too so the dynamic body/gear reverts.
			const UInt32 nowID0 = off ? off->refID : 0;
			const UInt32 nowID1 = def ? def->refID : 0;
			const UInt32 stale[2] = { oldRefID0, oldRefID1 };
			for (int i = 0; i < 2; ++i)
			{
				if (!stale[i] || stale[i] == nowID0 || stale[i] == nowID1) continue;
				TESForm* f = LookupFormByID(stale[i]);
				if (f && f->IsReference())
					DynamicRefreshActor((TESObjectREFR*)f, "lovers-idle");
			}
		}

		// Candidate polling. Lovers 1.4's main runtime keeps the pair in
		// xLoversPkrQuest.arPairs and leaves xLoversQuest.Offence/Deffence at
		// zero. Per-actor marker items are authoritative, so poll every actor
		// that a per-actor lovers: clause has seen in a scene, plus any loaded
		// NPC in the current cell found by the marker scan.
		static DWORD s_lastCellScan = 0;
		DWORD scanNow = GetTickCount();
		if (s_lastCellScan == 0 || (DWORD)(scanNow - s_lastCellScan) >= 500)
		{
			s_lastCellScan = scanNow;
			DynamicScanLoversCell();
		}
		std::vector<UInt32> ids(g_loversSeenRefs.begin(), g_loversSeenRefs.end());
		std::vector<UInt32> finished;
		for (UInt32 id : ids)
		{
			if (!g_loversSeenRefs.count(id)) continue;
			TESForm* f = LookupFormByID(id);
			if (!f || !f->IsReference())
			{
				finished.push_back(id);
				continue;
			}
			TESObjectREFR* r = (TESObjectREFR*)f;
			DynamicLoversState now;
			ReadDynamicLoversState(r, now);
			auto it = g_dynSeenState.find(id);
			if (it == g_dynSeenState.end())
			{
				g_dynSeenState.emplace(id, now);
				Log("[Dynamic] lovers participant observed ref=%08X scene=%d pos=%d group=%d stage=%d",
					id, now.scene, now.pos, now.group, now.stage);
				if (now.scene > 0)
					DynamicRefreshActor(r, "lovers-first");
				else
					finished.push_back(id);
			}
			else if (now != it->second)
			{
				const bool wasActive = it->second.scene > 0;
				it->second = now;
				Log("[Dynamic] lovers state changed (ref=%08X) scene=%d pos=%d group=%d stage=%d",
					id, now.scene, now.pos, now.group, now.stage);
				if (wasActive || now.scene > 0)
					DynamicRefreshActor(r, "lovers");
				if (now.scene == 0)
					finished.push_back(id);
			}
		}
		for (UInt32 id : finished)
		{
			g_loversSeenRefs.erase(id);
			g_dynSeenState.erase(id);
		}
	}
}

static bool g_dynFrameAliveLogged = false;

static void DynamicFrameTick(void)
{
	if (!s_DynamicEnabled || g_dynInTick) return;
	if (!g_dynFrameAliveLogged)
	{
		g_dynFrameAliveLogged = true;
		Log("[Dynamic] main-loop tick reached");
	}
	DWORD now = GetTickCount();
	if (g_dynLastFrameTick != 0 && (DWORD)(now - g_dynLastFrameTick) < s_DynamicIntervalMs)
		return;
	g_dynLastFrameTick = now;
	g_dynInTick = true;
	DynamicTick();
	g_dynInTick = false;
}

__declspec(naked) void DynamicMainLoopHookStub()
{
	__asm
	{
		pushad
		call DynamicFrameTick
		popad
		jmp dword ptr [g_dynOldMainLoopHook]
	}
}

static bool g_dynInstallFailedLogged = false;

// xOBSE loads plugins (and dispatches PostLoad) from CommandTable::Init, which
// runs BEFORE its Hook_Gameplay_Init installs the main-loop jump at 0x40F19D.
// So PostLoad never sees an E9 there. Retry from the first equipment call and
// from kMessage_GameInitialized; also self-heal if another plugin later
// replaces the jump (re-read target and re-chain to it).
static void DynamicEnsureInstalled(void)
{
	if (!s_DynamicEnabled || (!s_DynamicHasWeather && !s_DynamicHasLovers)) return;
	if (g_dynInstallFailedLogged) return;

	void* cur = ReadJumpTarget(kMainLoopPatchAddr);
	if (!cur || !IsExecutableAddress((UInt32)cur))
		return; // not initialised yet; caller retries

	if (cur == (void*)DynamicMainLoopHookStub)
	{
		g_dynHookInstalled = true;
		return;
	}

	g_dynOldMainLoopHook = cur;
	if (!WriteJump(kMainLoopPatchAddr, (void*)DynamicMainLoopHookStub))
	{
		Log("[Dynamic] ERROR: could not chain main-loop hook at %08X (current target %08X)",
			kMainLoopPatchAddr, (UInt32)cur);
		g_dynInstallFailedLogged = true;
		g_dynOldMainLoopHook = nullptr;
		return;
	}
	if (!g_dynHookInstalled)
		Log("[Dynamic] ON: interval=%ums weather=%s lovers=%s (chained main-loop target @%08X)",
			s_DynamicIntervalMs, s_DynamicHasWeather ? "yes" : "no", s_DynamicHasLovers ? "yes" : "no", (UInt32)cur);
	else
		Log("[Dynamic] main-loop chain replaced/restored (previous target @%08X)", (UInt32)cur);
	g_dynHookInstalled = true;
}

static void DynamicInstallTickHook(void)
{
	if (!s_DynamicEnabled) return;
	if (!s_DynamicHasWeather && !s_DynamicHasLovers)
	{
		Log("[Dynamic] enabled but no dynamic rules with lovers:/wtr: clauses; watcher idle");
		return;
	}
	DynamicEnsureInstalled();
	if (!g_dynHookInstalled)
		Log("[Dynamic] main-loop hook not present yet at PostLoad (xOBSE patches it after plugin load); will retry");
}

// ============================================================
//  Equipment hook stub (mirrors Blockhead's)
// ============================================================

__declspec(naked) void EquipHookStub()
{
	__asm
	{
		push	ecx
		call	SuffixHandler
		mov		eax, 0x00469235
		jmp		eax
	}
}

// ============================================================
//  OBSE messaging integration
// ============================================================

static const OBSEInterface* g_OBSE = nullptr;
static OBSEMessagingInterface* g_messaging = nullptr;
static bool g_postLoadChecked = false;

static void InstallHooks(void)
{
	Log("[Hook] installing hooks");

	HMODULE game = GetModuleHandle(nullptr);
	if (!game || !IsAddressInModule(kEquipHookAddress, game) || !IsAddressInModule(kHeadFaceGenFn, game))
	{
		Log("[Hook] ERROR: hook addresses are not inside the game module; aborting hook install");
		return;
	}

	// Resolve the inner handler from Blockhead's E9 stub, validate it, then
	// replace the hook with our stub. Returns the inner handler on success.
	auto resolve = [](const char* name, UInt32 hookAddr, void* replacement) -> void*
	{
		void* stub = ReadJumpTarget(hookAddr);
		if (!stub || !IsExecutableAddress((UInt32)stub))
		{
			Log("[Hook] ERROR: no valid Blockhead %s hook at %08X", name, hookAddr);
			return nullptr;
		}
		void* inner = FindCallTargetInStub(stub, 24);
		if (!inner || !IsExecutableAddress((UInt32)inner))
		{
			Log("[Hook] ERROR: invalid Blockhead %s handler at %08X", name, hookAddr);
			return nullptr;
		}
		if (!WriteJump(hookAddr, replacement))
		{
			Log("[Hook] ERROR: could not patch %s hook at %08X", name, hookAddr);
			return nullptr;
		}
		return inner;
	};

	g_BlockheadEquipInner = resolve("equipment", kEquipHookAddress, (void*)EquipHookStub);
	if (g_BlockheadEquipInner)
		Log("[Hook] Blockhead equipment handler @ %08X; equipment hook installed", (UInt32)g_BlockheadEquipInner);

	g_BlockheadTexInner = resolve("body texture", kBodyTexHookAddr, (void*)BodyTextureHook);
	if (g_BlockheadTexInner)
		Log("[Hook] body texture hook installed (blockhead inner @ %08X)", (UInt32)g_BlockheadTexInner);

	void* innerA = resolve("body model A", kBodyModelAHook, (void*)BodyModelAHook);
	if (innerA)
	{
		g_BlockheadModelInner = innerA;
		Log("[Hook] body model A hook installed (blockhead inner @ %08X)", (UInt32)innerA);
	}

	void* innerB = resolve("body model B", kBodyModelBHook, (void*)BodyModelBHook);
	if (innerB)
	{
		if (!g_BlockheadModelInner)
			g_BlockheadModelInner = innerB;
		Log("[Hook] body model B hook installed (blockhead inner @ %08X)", (UInt32)innerB);
	}

	g_BlockheadEGTInner = resolve("body EGT", kBodyEGTHookAddr, (void*)BodyEGTHook);
	if (g_BlockheadEGTInner)
		Log("[Hook] body EGT hook installed (blockhead inner @ %08X)", (UInt32)g_BlockheadEGTInner);

	// Head facegen entry detour (opt-in).
	// Vanilla first instructions at 0x52CD50: "6A FF" (push -1, 2 bytes) +
	// "68 08 6B 9D 00" (push SEH offset, 5 bytes) = 7 bytes, ending right
	// before the SEH registration (mov eax, fs:0). Copy exactly 7.
	if (!EquipSuffix::s_HeadOverride)
	{
		Log("[Hook] head facegen detour disabled by INI; leaving 0x%08X untouched", kHeadFaceGenFn);
	}
	else
	{
		if (*(const BYTE*)kHeadFaceGenFn != 0x6A)
			Log("[Hook] WARNING: 0x%08X does not start with vanilla 'push -1'; another hook may already be present", kHeadFaceGenFn);

		g_HeadFaceGenTrampoline = BuildTrampoline(kHeadFaceGenFn, 7);
		if (g_HeadFaceGenTrampoline)
		{
			if (PatchJumpN(kHeadFaceGenFn, (void*)HeadFaceGenHook, 7))
				Log("[Hook] head facegen detour installed at %08X (trampoline @ %08X)",
					kHeadFaceGenFn, (UInt32)g_HeadFaceGenTrampoline);
			else
			{
				Log("[Hook] ERROR: could not patch head facegen detour at %08X", kHeadFaceGenFn);
				VirtualFree(g_HeadFaceGenTrampoline, 0, MEM_RELEASE);
				g_HeadFaceGenTrampoline = nullptr;
			}
		}
		else
			Log("[Hook] ERROR: could not build head facegen trampoline at %08X", kHeadFaceGenFn);
	}

	DynamicInstallTickHook();

	if (EquipSuffix::s_LogFile) fflush(EquipSuffix::s_LogFile);
}

static void UnifiedMessageHandler(OBSEMessagingInterface::Message* msg)
{
	if (!msg) return;

	if (msg->type == OBSEMessagingInterface::kMessage_PostLoad)
	{
		if (g_postLoadChecked) return;
		g_postLoadChecked = true;

		if (!g_OBSE)
		{
			EquipSuffix::Log("[MSG] ERROR: no OBSE interface stored");
			return;
		}

		InstallHooks();
	}
	else if (msg->type == OBSEMessagingInterface::kMessage_GameInitialized)
	{
		// xOBSE has finished its own hook installation by now (or a later
		// plugin has replaced the main-loop jump; DynamicEnsure re-chains).
		DynamicEnsureInstalled();
	}
}

extern "C"
{
	bool OBSEPlugin_Query(const OBSEInterface* obse, PluginInfo* info)
	{
		info->infoVersion = PluginInfo::kInfoVersion;
		info->name = "Blockhead EquipSuffix";
		info->version = 1;

		g_pluginHandle = obse->GetPluginHandle();

		if (obse->isEditor) return false;
		if (obse->oblivionVersion != OBLIVION_VERSION_1_2_416) return false;
		if (obse->obseVersion < 21) return false;

		return true;
	}

	bool OBSEPlugin_Load(const OBSEInterface* obse)
	{
		EquipSuffix::ParseINI();

		g_OBSE = obse;
		g_pluginHandle = obse->GetPluginHandle();

		g_messaging = (OBSEMessagingInterface*)obse->QueryInterface(kInterface_Messaging);
		if (!g_messaging)
		{
			EquipSuffix::Log("[MSG] ERROR: messaging interface unavailable");
			return false;
		}

		// Register with sender "OBSE" to receive OBSE-core messages
		// (kMessage_PostLoad), so InstallHooks runs once all plugins load.
		// (RegisterListener's 2nd arg is the SENDER name, not an event mask.)
		g_messaging->RegisterListener(g_pluginHandle, "OBSE", UnifiedMessageHandler);

		EquipSuffix::Log("BlockheadEquipSuffix 0.1-alpha loaded; hook install deferred to PostLoad.");
		if (EquipSuffix::s_LogFile) fflush(EquipSuffix::s_LogFile);
		return true;
	}
}

BOOL WINAPI DllMain(HANDLE hDllHandle, DWORD dwReason, LPVOID lpreserved)
{
	if (dwReason == DLL_PROCESS_DETACH)
		EquipSuffix::Clear();
	return TRUE;
}
