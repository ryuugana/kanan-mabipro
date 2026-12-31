#include "EntityViewer.hpp"

#include <Windows.h>

#include <imgui.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <String.hpp>

#include "Kanan.hpp"
#include "Creature.hpp"
#include "Prop.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
	namespace {
		//
		// Where the entities live (MabiPro 700.2 x64 layout):
		//
		// Characters: pleione::CFactory is the client's character factory (a TSingleton, its
		// instance pointer sits at Pleione+0xD300F0). The character map is at factory + 0x48 and
		// its list head at factory + 0x50; the entries are chained through the node pointer:
		//   node + 0x00 next, node + 0x08 object id (uint64), node + 0x10 pleione::CCharacter*.
		//
		// Props: CWorld (pointer variable at Pleione+0xD300B8) + 0x18 -> core::ITerrain*
		// (= pleione::CGameTerrain; FUN_180018f93). terrain + 0x248 -> core::IRegion*
		// (= pleione::CGameRegion; FUN_180018f93 reads the region id at +0x7C, which is
		// core::IRegion::GetID, Standard 0x1800d74d4). region + 0xF0 -> area list head
		// (Standard core::IRegion::GetAreaList 0x180282f48 / GetLastArea 0x18028307c: node
		// + 0x00 next, node + 0x10 core::IArea*). area + 0x10 -> core::IAreaContext*
		// (Standard core::IArea::Context 0x1802609a6; the context is a core::CAreaContext,
		// ctor 0x180285818, vtable 0x1803235c8). context + 0xF0 -> prop tree (stlpx_std RB tree:
		// header at ctx + 0xF0, root at + 0xF8, leftmost at + 0x100, count at + 0x110; node
		// + 0x08 parent, + 0x10 left, + 0x18 right, + 0x20 key (entity id), + 0x28
		// core::IPropEntity*. Evidence: ctor 0x180285818, GetPropEntity 0x180287d42 (slot 0x1E0:
		// tree walk on key +0x20, returns +0x28), iteration 0x180287dde/0x180287e56 (starts at
		// *(ctx+0x100)), successor 0x1802a52d0).
		//
		// core::IPropEntity itself widened/shifted in the x64 build (old 603.1 x86 offsets in
		// parentheses). Anchors from the 700.2 Standard.dll getters:
		//   +0x18 entity name CStringT   (603.1 +0x0C; IObjectEntity::GetEntityName 0x18028cea4)
		//   +0x70 state name CStringT    (603.1 +0x50; IPropEntity::GetCurStateName 0x180093acc,
		//                                 SetCurStateName 0x18009371a)
		//   +0x91 fixed altitude flag    (603.1 +0x6D, 606.1 +0x65; byte next to the +0x90 flag,
		//                                 zeroed by InitValue's u16 write at +0x90 and copied
		//                                 by the IPropEntity copy ctor — inferred, not a getter)
		//   +0xA4 class id               (603.1 +0x78; IPropEntity::GetClassID 0x180093a7e)
		//   +0xA8 region                 (603.1 +0x7C; SPropAppearance field 1, GetAppearance 0x180093a10)
		//   +0xAC X, +0xB0 altitude, +0xB4 Y, +0xB8 direction, +0xBC scale
		//   +0xC0..+0xE3 nine colors     (IPropEntity::GetColor 0x180093a86, GetAppearance;
		//                                 GetEntityAltitude 0x18009367c / Direction 0x180093686 /
		//                                 Scale 0x180093690 read +0xB0/+0xB8/+0xBC)
		//   +0xF0 title key CStringT     (603.1 +0xC0; IPropEntity::GetTitleKey 0x180093b8e)
		// The old 603.1 offsets (+0x0C name, +0x50 state, +0xC0 title, +0x78... appearance) were
		// still in readProp() and treated ordinary object fields as esl::CStringT, which is what
		// made GetSafeContent read garbage pointers (faults at 0x1E / 0xFFFFFFFF).
		//
		uintptr_t g_factoryBlock = 0;
		uintptr_t g_worldBlock = 0;

		// esl::CStringT<wchar_t>::GetSafeContent - reads the text of an esl::CStringT field.
		using EslStringContentFn = const wchar_t* (__thiscall*)(const void*);
		EslStringContentFn g_eslStringContent = nullptr;

		// core::IConditionMgr::IsIn - the condition flag test the client uses for the
		// overhead condition balloon (ids 0..0xA0).
		using ConditionIsInFn = bool (__thiscall*)(const void*, int);
		ConditionIsInFn g_conditionIsIn = nullptr;

		// Equipment: CCharacter + 0x2d0 -> pleione::CEquipment (0x820 bytes; allocated in
		// FUN_1801c6940 via FUN_180210494). The applied appearance records start at +0x10, 17 slots
		// of 0x38 bytes each (FUN_180210494 initialises the 0x3b8-byte record array at +0x10;
		// FUN_180218c76 rebuilds slots 0..0x10). Record-relative fields, all from the 700.2
		// Pleione corpus: +0x00 valid (FUN_1802159da tests == 1, FUN_180210db8 sets 1), +0x04 item
		// id u32 (FUN_180210db8/FUN_180213156), +0x09 part-type byte (C4 layer; FUN_180210db8,
		// FUN_180213348), +0x0c state/figures dword (FUN_180210db8 param_4; low byte tested by
		// FUN_18021544e/FUN_1802154ca/FUN_180219c9c), +0x10 byte (FUN_180210db8 param_5),
		// +0x14/+0x18/+0x1c the three colors c1/c2/c3 (FUN_180210db8, FUN_1802181c8), +0x20 built
		// flag (FUN_180213348 clears), +0x28 esl::CMetaData 0x10 bytes (EBLM1..3 / EBCL1..2;
		// FUN_180210c68, FUN_18021aa66). The slot for a pocket comes from the client's own pocket
		// -> slot table (Pleione FUN_1802111d2 reads the 0x33 dword table at 0x1808a6624 indexed
		// by pocket + 2: 3->6, 4->7, 5->1, 6->4, 7->5, 8->2, 9->8, 10->10, 0xb->0xb, 0xc/0xe->0xc,
		// 0xd/0xf->0xd, 0x10->0xf, 0x11->0x10 — unchanged from 606.1). Unlike inventory (only the
		// local player has one) this is filled for local, remote and NPC characters.
		struct SlotPocket {
			int slot;
			uint32_t pocket;
		};

		constexpr SlotPocket slotPockets[] = {
			{ 1, 5 },   // Armor
			{ 2, 8 },   // Head
			{ 4, 6 },   // Glove
			{ 5, 7 },   // Shoe
			{ 6, 3 },   // Face
			{ 7, 4 },   // Hair
			{ 8, 9 },   // Robe
			{ 10, 10 }, // R Hand 1
			{ 11, 11 }, // R Hand 2
			{ 12, 12 }, // L Hand 1
			{ 13, 13 }, // L Hand 2
			{ 15, 16 }, // Acc 1
			{ 16, 17 }, // Acc 2
		};

		constexpr int maxCharacters = 4096;
		constexpr int maxProps = 16384;
		constexpr int conditionCount = 0xA1;
		constexpr int maxItems = 32;
		constexpr uintptr_t equipmentRecordSize = 0x38;  // 700.2 (was 0x2c)
		constexpr uintptr_t equipmentRecords = 0x10;     // 700.2: records start after vftable+owner (was 0x08)

		struct CharacterRef {
			uint64_t  id;
			uintptr_t pointer;
		};

		struct PropRef {
			uint64_t  id;
			uintptr_t pointer;
		};

		// POD snapshot of one pleione::CCharacter, read inside a single SEH frame.
		struct RawCharacter {
			uint64_t id;
			wchar_t  name[64];
			wchar_t  standStyle[64];
			wchar_t  mateName[64];

			uint32_t race;
			uint8_t  skinColor;
			uint8_t  eyeType;
			uint8_t  eyeColor;
			uint8_t  mouthType;

			uint32_t status;
			uint32_t statusEx;

			float    height;
			float    weight;
			float    upper;
			float    lower;

			uint32_t region;
			uint32_t x;
			uint32_t y;
			int8_t   direction;
			uint32_t battleState;
			uint8_t  weaponSet;

			uint32_t color1;
			uint32_t color2;
			uint32_t color3;
			float    combatPower;

			float    life;
			float    lifeMaxBase;
			float    lifeMaxMod;
			float    lifeInjured;

			uint16_t title;
			uint16_t optionTitle;
			uint64_t titleApplied;

			uint64_t conditions[4];

			ItemInfo items[maxItems];
			int      itemCount;
		};

		// POD snapshot of one core::IPropEntity.
		struct RawProp {
			uint64_t id;
			wchar_t  name[64];
			wchar_t  title[64];
			wchar_t  state[128];

			uint32_t classId;
			uint32_t region;
			float    x;
			float    altitude;
			float    y;
			float    direction;
			float    scale;
			uint32_t colors[9];
			uint8_t  fixedAltitude;
		};

		// Copies the contents of an esl::CStringT<wchar_t> field (address of the CStringT
		// itself, e.g. parameter + 0x14) into OUT. Plain data only, so it is safe in __try.
		void copyEslString(uintptr_t field, wchar_t* out, size_t capacity) {
			if (out == nullptr || capacity == 0) {
				return;
			}

			out[0] = L'\0';

			if (g_eslStringContent == nullptr) {
				return;
			}

			__try {
				const wchar_t* text = g_eslStringContent((const void*)field);

				if (text != nullptr) {
					size_t i = 0;

					for (; i + 1 < capacity && text[i] != L'\0'; ++i) {
						out[i] = text[i];
					}

					out[i] = L'\0';
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				out[0] = L'\0';
			}
		}

		string toUtf8(const wchar_t* text) {
			return narrow(wstring_view(text));
		}

		//
		// Reading a character straight from memory.
		//
		// 700.2 x64: pleione::CCharacter + 0xA8 -> CParameter (core::IParameterBase2; old +0x88). The
		// field offsets below are the ones the Standard.dll IParameterBase2 getters read in 700.2
		// (GetType +0x70, GetSkinColor +0x80, GetStatus +0xc0, GetScaleHeight +0xe0, GetPositionX
		// +0x130, GetDirection +0x150, GetBattleState +0x160, GetWeaponSet +0x170, GetCombatPower
		// +0x1b0, GetName +0x28, GetMotionType +0x1c0, GetLife +0x1d8, GetLifeMaxBase +0x1e8,
		// GetLifeMaxMod +0x208; weight/upper/lower/colors/lifeInjured follow the same +0x10 spacing).
		// CCharacter + 0xC8 -> CTitleMgr, + 0xD0 -> CMateMgr, + 0xE0 -> CConditionMgr (old 0x98/0x9c/0xa4).
		//
		bool readCharacter(uintptr_t character, uint64_t id, RawCharacter& out) {
			bool ok = true;

			out.id = id;
			out.name[0] = L'\0';
			out.standStyle[0] = L'\0';
			out.mateName[0] = L'\0';
			out.itemCount = 0;
			memset(out.conditions, 0, sizeof(out.conditions));

			__try {
				const uintptr_t parameter = *(const uintptr_t*)(character + 0xA8); // 700.2: CCharacter+0xA8 (old +0x88)

				if (parameter == 0) {
					ok = false;
				}
				else {
					out.race = *(const uint32_t*)(parameter + 0x70);
					out.skinColor = *(const uint8_t*)(parameter + 0x80);
					out.eyeType = *(const uint8_t*)(parameter + 0x90);
					out.eyeColor = *(const uint8_t*)(parameter + 0xa0);
					out.mouthType = *(const uint8_t*)(parameter + 0xb0);

					out.status = *(const uint32_t*)(parameter + 0xc0);
					out.statusEx = *(const uint32_t*)(parameter + 0xd0);

					out.height = *(const float*)(parameter + 0xe0);
					out.weight = *(const float*)(parameter + 0xf0);
					out.upper = *(const float*)(parameter + 0x100);
					out.lower = *(const float*)(parameter + 0x110);

					out.region = *(const uint32_t*)(parameter + 0x120);
					out.x = *(const uint32_t*)(parameter + 0x130);
					out.y = *(const uint32_t*)(parameter + 0x140);
					out.direction = *(const int8_t*)(parameter + 0x150);
					out.battleState = *(const uint32_t*)(parameter + 0x160);
					out.weaponSet = *(const uint8_t*)(parameter + 0x170);

					out.color1 = *(const uint32_t*)(parameter + 0x180);
					out.color2 = *(const uint32_t*)(parameter + 0x190);
					out.color3 = *(const uint32_t*)(parameter + 0x1a0);
					out.combatPower = *(const float*)(parameter + 0x1b0);

					out.life = *(const float*)(parameter + 0x1d8);
					out.lifeMaxBase = *(const float*)(parameter + 0x1e8);
					out.lifeInjured = *(const float*)(parameter + 0x1f8);
					out.lifeMaxMod = *(const float*)(parameter + 0x208);

					copyEslString(parameter + 0x28, out.name, _countof(out.name));
					copyEslString(parameter + 0x1c0, out.standStyle, _countof(out.standStyle));

					// Title manager: CCharacter + 0xC8 -> pleione::CTitleMgr, which derives from
					// core::ITitleMgr (Pleione FUN_1801c548a stores the new CTitleMgr at +0xC8;
					// FUN_1801a4712 is its ctor). 700.2 field offsets from the Standard.dll
					// ITitleMgr exports: GetSelectedTitle 0x1801e456e = *(u16*)(this+0x20),
					// GetTitleAppliedTime 0x1801e4580 = *(u64*)(this+0x28), GetSelectedOption
					// 0x1801e4574 = *(u16*)(this+0x30); the ITitleMgr ctor 0x1801e4dbc zeroes
					// those same three slots (the old 606.1 offsets +0x10/+0x18/+0x20 are gone).
					const uintptr_t titleMgr = *(const uintptr_t*)(character + 0xC8); // 700.2 (old +0x98)

					if (titleMgr != 0) {
						out.title = *(const uint16_t*)(titleMgr + 0x20);
						out.titleApplied = *(const uint64_t*)(titleMgr + 0x28);
						out.optionTitle = *(const uint16_t*)(titleMgr + 0x30);
					}

					// Mate manager: CCharacter + 0xD0 -> pleione::CMateMgr, deriving from
					// core::IMateMgr (Pleione FUN_1801c548a / ctor FUN_180325c5e). The partner
					// name is the CStringT at +0x10 (Standard IMateMgr::GetMateName 0x1801f1b44
					// copies the CStringT at this+0x10; IMateMgr ctor 0x1801f1750 builds it there).
					const uintptr_t mateMgr = *(const uintptr_t*)(character + 0xD0); // 700.2 (old +0x9c)

					if (mateMgr != 0) {
						copyEslString(mateMgr + 0x10, out.mateName, _countof(out.mateName));
					}

					// Conditions: the same flag test the client's IsIn does.
					const uintptr_t conditionMgr = *(const uintptr_t*)(character + 0xE0); // 700.2 (old +0xa4)

					if (conditionMgr != 0 && g_conditionIsIn != nullptr) {
						for (int i = 0; i < conditionCount; ++i) {
							if (g_conditionIsIn((const void*)conditionMgr, i)) {
								out.conditions[i >> 6] |= (1ULL << (i & 63));
							}
						}
					}

					// Equipped items: the character's equipment appearance records.
					const uintptr_t equipment = *(const uintptr_t*)(character + 0x2D0); // 700.2 (old +0x19c)

					if (equipment != 0) {
						for (const auto& slotPocket : slotPockets) {
							if (out.itemCount >= maxItems) {
								break;
							}

							const uintptr_t record = equipment + equipmentRecords + (uintptr_t)slotPocket.slot * equipmentRecordSize;

							if (*(const uint8_t*)record == 0) {
								continue;
							}

							ItemInfo& info = out.items[out.itemCount++];
							memset(&info, 0, sizeof(info));
							info.Pocket = (int)slotPocket.pocket;
							info.Id = (int)*(const uint32_t*)(record + 0x04);
							info.Color1 = *(const uint32_t*)(record + 0x14);
							info.Color2 = *(const uint32_t*)(record + 0x18);
							info.Color3 = *(const uint32_t*)(record + 0x1c);
							// +0x0c is the 4-byte state/figures dword the client fills from the equip
							// message (FUN_180210db8 param_4), +0x10 the companion byte (param_5) —
							// same relative offsets as the old client; the 3 figure bytes proper now
							// live in the record's CMetaData at +0x28 (EBLM1..3), not read here.
							memcpy(&info.State, (const void*)(record + 0x0c), 4);
							info.KnockCount = *(const uint8_t*)(record + 0x10);
						}
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				ok = false;
			}

			return ok;
		}

		//
		// Reading a prop straight from memory.
		//
		// core::IPropEntity 700.2 (x64): +0x18 entity name (CStringT), +0x70 state name
		// (CStringT), +0x91 fixed altitude flag, +0xA4 class id, +0xA8 region, +0xAC X,
		// +0xB0 altitude, +0xB4 Y, +0xB8 direction, +0xBC scale, +0xC0..+0xE3 the nine
		// colors, +0xF0 title key (CStringT). These are the fields GetEntityName,
		// GetCurStateName/GetTitleKey, GetClassID, GetAppearance, GetColor and
		// GetEntityAltitude/Direction/Scale read in the 700.2 Standard.dll.
		//
		bool readProp(uintptr_t prop, uint64_t id, RawProp& out) {
			bool ok = true;

			out.id = id;
			out.name[0] = L'\0';
			out.title[0] = L'\0';
			out.state[0] = L'\0';
			memset(out.colors, 0, sizeof(out.colors));

			if (prop < 0x10000 || prop > 0x00007FFFFFFFFFFFULL) {
				return false;
			}

			__try {
				out.classId = *(const uint32_t*)(prop + 0xA4);
				out.region = *(const uint32_t*)(prop + 0xA8);
				out.x = *(const float*)(prop + 0xAC);
				out.altitude = *(const float*)(prop + 0xB0);
				out.y = *(const float*)(prop + 0xB4);
				out.direction = *(const float*)(prop + 0xB8);
				out.scale = *(const float*)(prop + 0xBC);

				for (int i = 0; i < 9; ++i) {
					out.colors[i] = *(const uint32_t*)(prop + 0xC0 + i * 4);
				}

				out.fixedAltitude = *(const uint8_t*)(prop + 0x91);

				copyEslString(prop + 0x18, out.name, _countof(out.name));
				copyEslString(prop + 0x70, out.state, _countof(out.state));
				copyEslString(prop + 0xF0, out.title, _countof(out.title));
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				ok = false;
			}

			return ok;
		}

		// Walks CFactory's character list into OUT. Plain data only (SEH-safe).
		bool collectCharacters(uintptr_t factoryBlock, CharacterRef* out, int capacity, int& count) {
			bool ok = true;
			count = 0;

			__try {
				const uintptr_t factory = *(const uintptr_t*)factoryBlock;

				if (factory != 0) {
					uintptr_t node = *(const uintptr_t*)(factory + 0x50); // 700.2: map head at CFactory+0x50 (old +0x28)
					int guard = 0;

					while (node != 0 && count < capacity && guard++ < 20000) {
						CharacterRef& ref = out[count];
						ref.id = *(const uint64_t*)(node + 0x08);
						ref.pointer = *(const uintptr_t*)(node + 0x10);

						if (ref.pointer != 0) {
							++count;
						}

						node = *(const uintptr_t*)node;
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				ok = false;
			}

			return ok;
		}

		// Cheap sanity check for a user-mode pointer before dereferencing it: heap objects
		// are at least 8-byte aligned and live above the null page. A bad node is skipped
		// instead of raising an access violation the SEH frame would have to eat.
		bool plausiblePtr(uintptr_t p) {
			return p >= 0x10000 && p < 0x00007FFFFFFFFFFFULL && (p & 7) == 0;
		}

		// In-order successor of an stlpx_std RB tree node: node +0x08 parent, +0x10 left,
		// +0x18 right. Same traversal as the client's own tree increment (Standard.dll
		// FUN_1802a52d0); the old 606.1 x86 layout was parent +0x04, left +0x08, right +0x0c.
		uintptr_t treeNext(uintptr_t node) {
			uintptr_t right = *(const uintptr_t*)(node + 0x18);

			if (right == 0) {
				uintptr_t parent = *(const uintptr_t*)(node + 0x08);

				if (!plausiblePtr(parent)) {
					return 0;
				}

				if (node == *(const uintptr_t*)(parent + 0x18)) {
					do {
						node = parent;
						parent = *(const uintptr_t*)(node + 0x08);

						if (!plausiblePtr(parent)) {
							return 0;
						}
					} while (node == *(const uintptr_t*)(parent + 0x18));
				}

				if (*(const uintptr_t*)(node + 0x18) == parent) {
					parent = node;
				}

				return parent;
			}

			if (!plausiblePtr(right)) {
				return 0;
			}

			uintptr_t left = *(const uintptr_t*)(right + 0x10);

			if (left != 0) {
				do {
					if (!plausiblePtr(left)) {
						return 0;
					}

					right = left;
					left = *(const uintptr_t*)(left + 0x10);
				} while (left != 0);
			}

			return right;
		}

		// Walks every area's prop tree of the current region into OUT. Plain data only.
		//
		// 700.2 chain (all verified in the 700.2 corpus):
		//   CWorld + 0x18            -> core::ITerrain*       (Pleione FUN_180018f93)
		//   terrain + 0x248          -> core::IRegion*        (FUN_180018f93; region id +0x7C =
		//                                                        Standard core::IRegion::GetID 0x1800d74d4)
		//   region + 0xF0            -> area list head        (Standard IRegion::GetAreaList 0x180282f48,
		//                                                        GetLastArea 0x18028307c: node +0x00 next,
		//                                                        node +0x10 core::IArea*)
		//   area + 0x10              -> core::IAreaContext*   (Standard IArea::Context 0x1802609a6; the
		//                                                        context is a core::CAreaContext, ctor
		//                                                        0x180285818, vtable 0x1803235c8)
		//   context + 0xF0           -> prop RB tree          (ctor 0x180285818: header at ctx+0xF0,
		//                                                        root at +(0xF0+8), leftmost at +(0xF0+0x10))
		//   node + 0x08 parent, +0x10 left, +0x18 right, +0x20 key (entity id), +0x28 IPropEntity*
		//                              (Standard CAreaContext::GetPropEntity slot 0x1E0 = 0x180287d42;
		//                               iteration 0x180287dde / 0x180287e56; successor 0x1802a52d0)
		bool collectProps(uintptr_t worldBlock, PropRef* out, int capacity, int& count) {
			bool ok = true;
			count = 0;

			__try {
				const uintptr_t world = *(const uintptr_t*)worldBlock;
				const uintptr_t terrain = plausiblePtr(world) ? *(const uintptr_t*)(world + 0x18) : 0;
				const uintptr_t region = plausiblePtr(terrain) ? *(const uintptr_t*)(terrain + 0x248) : 0;

				if (plausiblePtr(region)) {
					// The area list node is { next +0x00, prev +0x08, IArea* +0x10 }.
					uintptr_t areaNode = *(const uintptr_t*)(region + 0xF0);
					int areaGuard = 0;

					while (plausiblePtr(areaNode) && count < capacity && areaGuard++ < 20000) {
						const uintptr_t area = *(const uintptr_t*)(areaNode + 0x10);
						const uintptr_t context = plausiblePtr(area) ? *(const uintptr_t*)(area + 0x10) : 0;

						if (plausiblePtr(context)) {
							const uintptr_t header = context + 0xF0;
							uintptr_t node = *(const uintptr_t*)(context + 0x100); // leftmost
							int guard = 0;

							while (node != 0 && node != header && count < capacity && guard++ < 20000) {
								if (!plausiblePtr(node)) {
									break;
								}

								const uintptr_t prop = *(const uintptr_t*)(node + 0x28);

								if (plausiblePtr(prop)) {
									out[count].id = *(const uint64_t*)(node + 0x20);
									out[count].pointer = prop;
									++count;
								}

								node = treeNext(node);
							}
						}

						areaNode = *(const uintptr_t*)areaNode;
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				ok = false;
			}

			return ok;
		}

		void applyCharacter(Creature& creature, const RawCharacter& raw) {
			creature.Type = 5;   // the packet type all public characters came in with
			creature.Name = toUtf8(raw.name);
			creature.Race = (int)raw.race;

			creature.SkinColor = raw.skinColor;
			creature.EyeType = raw.eyeType;
			creature.EyeColor = raw.eyeColor;
			creature.MouthType = raw.mouthType;

			creature.State = raw.status;
			creature.StateEx = raw.statusEx;

			creature.Height = raw.height;
			creature.Weight = raw.weight;
			creature.Upper = raw.upper;
			creature.Lower = raw.lower;

			creature.Region = (int)raw.region;
			creature.X = (int)raw.x;
			creature.Y = (int)raw.y;
			creature.Direction = (uint8_t)raw.direction;
			creature.BattleState = (int)raw.battleState;
			creature.WeaponSet = raw.weaponSet;

			creature.Color1 = raw.color1;
			creature.Color2 = raw.color2;
			creature.Color3 = raw.color3;
			creature.CombatPower = raw.combatPower;

			creature.StandStyle = toUtf8(raw.standStyle);

			creature.LifeRaw = raw.life;
			creature.LifeMaxBase = raw.lifeMaxBase;
			creature.LifeMaxMod = raw.lifeMaxMod;
			creature.LifeInjured = raw.lifeInjured;

			creature.Title = raw.title;
			creature.TitleApplied = raw.titleApplied;
			creature.OptionTitle = raw.optionTitle;

			creature.MateName = toUtf8(raw.mateName);

			creature.Conditions.clear();

			for (int i = 0; i < conditionCount; ++i) {
				if (raw.conditions[i >> 6] & (1ULL << (i & 63))) {
					creature.Conditions.push_back((uint32_t)i);
				}
			}

			creature.Items.clear();

			for (int i = 0; i < raw.itemCount; ++i) {
				creature.Items[(long long)i] = raw.items[i];
			}
		}

		void applyProp(Prop& prop, const RawProp& raw) {
			prop.Id = (int)raw.classId;

			prop.State = toUtf8(raw.state);
			prop.Name = toUtf8(raw.name);
			prop.Title = toUtf8(raw.title);

			prop.Info.Id = (int32_t)raw.classId;
			prop.Info.Region = (int32_t)raw.region;
			prop.Info.X = raw.x;
			prop.Info.Altitude = raw.altitude;
			prop.Info.Y = raw.y;
			prop.Info.Direction = raw.direction;
			prop.Info.Scale = raw.scale;
			prop.Info.Color1 = raw.colors[0];
			prop.Info.Color2 = raw.colors[1];
			prop.Info.Color3 = raw.colors[2];
			prop.Info.Color4 = raw.colors[3];
			prop.Info.Color5 = raw.colors[4];
			prop.Info.Color6 = raw.colors[5];
			prop.Info.Color7 = raw.colors[6];
			prop.Info.Color8 = raw.colors[7];
			prop.Info.Color9 = raw.colors[8];
			prop.Info.FixedAltitude = raw.fixedAltitude;

			prop.Direction = raw.direction;
		}
	}

	EntityViewer::EntityViewer()
		: m_isEnabled{ false },
		m_window{ false },
		m_kananClosed{ false },
		m_lastRefresh{ 0 },
		m_loggedCharacters{ -1 },
		m_loggedProps{ -1 }
	{
		if (auto pleione = GetModuleHandleA("Pleione.dll")) {
			// 700.2: TSingleton blocks are no longer exported; CFactory at Pleione+0xD300F0, CWorld at
			// Pleione+0xD300B8 (8-byte pointer variables; see recon/G4.md and GroundDrawing.cpp).
			g_factoryBlock = (uintptr_t)pleione + 0xD300F0;
			g_worldBlock = (uintptr_t)pleione + 0xD300B8;
		}

		if (auto esl = GetModuleHandleA("ESL.dll")) {
			g_eslStringContent = (EslStringContentFn)GetProcAddress(esl,
				"?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ");
		}

		if (auto standard = GetModuleHandleA("Standard.dll")) {
			g_conditionIsIn = (ConditionIsInFn)GetProcAddress(standard, "?IsIn@IConditionMgr@core@@QEBA_NW4ECharacterCondition@@@Z");
		}

		log("[EntityViewer] factory block %p, world block %p, string content %p, condition IsIn %p",
			(void*)g_factoryBlock, (void*)g_worldBlock, (void*)g_eslStringContent, (void*)g_conditionIsIn);
	}

	void EntityViewer::onUI() {
		if (ImGui::TreeNode(getName().c_str())) {
			ImGui::TextWrapped("This mod keeps track of entity information while enabled, \"Show Window\" is necessary to view information logged.");
			ImGui::TextWrapped("This can be useful for seeing what a character is wearing or hidden values like conditions.");
			ImGui::TextWrapped("The window can be moved and resized.");
			ImGui::Dummy(ImVec2{ 10.0f, 10.0f });

			ImGui::Checkbox("Enable Entity Viewer", &m_isEnabled);
			ImGui::BeginDisabled(!m_isEnabled);
			ImGui::Checkbox("Show Window", &m_window);
			ImGui::BeginDisabled(!m_window);
			ImGui::Checkbox("Show when Kanan is closed", &m_kananClosed);
			ImGui::EndDisabled();
			ImGui::EndDisabled();
			ImGui::Dummy(ImVec2{ 5.0f, 5.0f });
			ImGui::TreePop();
		}
	}

	bool EntityViewer::onWindow() {
		if (m_isEnabled && m_window) {
			if (m_kananClosed || g_kanan->isUIOpen())
			{
				eWindow.Draw(&m_window, entities, entitiesMutex);
				return true;
			}
		}

		return false;
	}

	void EntityViewer::onFrame() {
		if (!m_isEnabled) {
			return;
		}

		const uint64_t now = GetTickCount64();

		if (now - m_lastRefresh < 500) {
			return;
		}

		m_lastRefresh = now;

		refresh();
	}

	void EntityViewer::onConfigLoad(const Config& cfg) {
		m_isEnabled = cfg.get<bool>("EntityViewer.Enabled").value_or(false);
		m_window = cfg.get<bool>("EntityViewer.Window").value_or(false);
		m_kananClosed = cfg.get<bool>("EntityViewer.KClosed").value_or(false);
	}

	void EntityViewer::onConfigSave(Config& cfg) {
		cfg.set<bool>("EntityViewer.Enabled", m_isEnabled);
		cfg.set<bool>("EntityViewer.Window", m_window);
		cfg.set<bool>("EntityViewer.KClosed", m_kananClosed);
	}

	void EntityViewer::refresh() {
		static CharacterRef characterRefs[maxCharacters];
		static PropRef propRefs[maxProps];

		int characterCount = 0;
		int propCount = 0;

		if (g_factoryBlock != 0) {
			collectCharacters(g_factoryBlock, characterRefs, maxCharacters, characterCount);
		}

		if (g_worldBlock != 0) {
			collectProps(g_worldBlock, propRefs, maxProps, propCount);
		}

		if (characterCount != m_loggedCharacters || propCount != m_loggedProps) {
			m_loggedCharacters = characterCount;
			m_loggedProps = propCount;
			log("[EntityViewer] %d characters, %d props", characterCount, propCount);
		}

		std::lock_guard<std::mutex> lock(entitiesMutex);

		// Index what is already on the list so updates do not need a linear search.
		std::unordered_map<long long, std::shared_ptr<IEntity>> index;
		index.reserve(entities.size() * 2 + 16);

		for (auto& entity : entities) {
			if (entity) {
				index.emplace(entity->GetEntityId(), entity);
			}
		}

		for (int i = 0; i < characterCount; ++i) {
			// Skip the client's own copies: the client-only dummies (id upper half 0) and
			// the character-select preview models (id starts with FFFF). Neither has a
			// spawn packet and neither belongs on the list.
			const uint64_t objectId = characterRefs[i].id;

			if ((objectId >> 32) == 0 || (objectId >> 48) == 0xFFFF) {
				continue;
			}

			RawCharacter raw{};

			if (!readCharacter(characterRefs[i].pointer, characterRefs[i].id, raw)) {
				continue;
			}

			std::shared_ptr<Creature> creature;
			auto it = index.find((long long)raw.id);

			if (it != index.end()) {
				creature = std::dynamic_pointer_cast<Creature>(it->second);
			}

			if (!creature) {
				creature = std::make_shared<Creature>();
				creature->EntityId = (long long)raw.id;
				entities.push_back(creature);
				index[(long long)raw.id] = creature;
			}

			applyCharacter(*creature, raw);
		}

		for (int i = 0; i < propCount; ++i) {
			RawProp raw{};

			if (!readProp(propRefs[i].pointer, propRefs[i].id, raw)) {
				continue;
			}

			std::shared_ptr<Prop> prop;
			auto it = index.find((long long)raw.id);

			if (it != index.end()) {
				prop = std::dynamic_pointer_cast<Prop>(it->second);
			}

			if (!prop) {
				prop = std::make_shared<Prop>();
				prop->EntityId = (long long)raw.id;
				entities.push_back(prop);
				index[(long long)raw.id] = prop;
			}

			applyProp(*prop, raw);
		}
	}
}
