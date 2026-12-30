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
		// Where the entities live (MabiPro 603.1 layout):
		//
		// Characters: pleione::CFactory is the client's character factory (a TSingleton, its
		// instance pointer sits at the exported s_pInstanceBlock). The character map is at
		// factory + 0x24 and the entries are chained through factory + 0x28:
		//   node + 0x00 next, node + 0x08 object id (uint64), node + 0x10 pleione::CCharacter*.
		//
		// Props: CWorld (exported s_pInstanceBlock) + 0x0C -> ITerrain, + 0x140 -> IRegion
		// (current region; 604.0 moved it from +0x15C), + 0xD0 -> area list head (node + 0x00
		// next, node + 0x10 area; 604.0 moved it from +0xCC, where *(list + 4) was the head).
		// Each area's context (area + 0x0C) holds a prop tree at +0x90
		// (stlport RB tree: header at ctx + 0x90, root at +0x94, leftmost at +0x98; node
		// + 0x04 parent, + 0x08 left, + 0x0C right, + 0x10 key (entity id), + 0x18
		// core::IPropEntity*).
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

		// Equipment: CCharacter + 0x19c -> pleione::CEquipment (0x618 bytes). The applied
		// appearance records live at +0x08, 17 slots of 0x2c bytes each: byte 0 = valid,
		// +0x04 item id, +0x0c the state/figures dword, +0x10 knock count, +0x14/+0x18/+0x1c
		// the three colors. The slot for a pocket comes from the client's own pocket -> slot
		// table (Pleione FUN_63941da1: 3->6, 4->7, 5->1, 6->4, 7->5, 8->2, 9->8, 10->10,
		// 0xb->0xb, 0xc/0xe->0xc, 0xd/0xf->0xd, 0x10->0xf, 0x11->0x10). Unlike inventory
		// (only the local player has one) this is filled for local, remote and NPC characters.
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
		constexpr uintptr_t equipmentRecordSize = 0x2c;
		constexpr uintptr_t equipmentRecords = 0x08;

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
		// pleione::CCharacter + 0x88 -> CParameter (core::IParameter / IParameterBase2). The
		// field offsets below are the ones the Standard.dll IParameterBase2 getters read
		// (GetType -> +0x38, GetSkinColor -> +0x44, GetStatus -> +0x64, GetScaleHeight ->
		// +0x7c, ... GetCombatPower -> +0x110, GetMotionType -> +0x11c, GetLife -> +0x128,
		// GetLifeMaxBase -> +0x134, GetLifeDamaged -> +0x140, GetLifeMaxMod -> +0x14c).
		// CCharacter + 0x98 -> CTitleMgr, + 0x9c -> CMateMgr, + 0xa4 -> CConditionMgr.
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
				const uintptr_t parameter = *(const uintptr_t*)(character + 0x88);

				if (parameter == 0) {
					ok = false;
				}
				else {
					out.race = *(const uint32_t*)(parameter + 0x38);
					out.skinColor = *(const uint8_t*)(parameter + 0x44);
					out.eyeType = *(const uint8_t*)(parameter + 0x4c);
					out.eyeColor = *(const uint8_t*)(parameter + 0x54);
					out.mouthType = *(const uint8_t*)(parameter + 0x5c);

					out.status = *(const uint32_t*)(parameter + 0x64);
					out.statusEx = *(const uint32_t*)(parameter + 0x70);

					out.height = *(const float*)(parameter + 0x7c);
					out.weight = *(const float*)(parameter + 0x88);
					out.upper = *(const float*)(parameter + 0x94);
					out.lower = *(const float*)(parameter + 0xa0);

					out.region = *(const uint32_t*)(parameter + 0xac);
					out.x = *(const uint32_t*)(parameter + 0xb8);
					out.y = *(const uint32_t*)(parameter + 0xc4);
					out.direction = *(const int8_t*)(parameter + 0xd0);
					out.battleState = *(const uint32_t*)(parameter + 0xd8);
					out.weaponSet = *(const uint8_t*)(parameter + 0xe4);

					out.color1 = *(const uint32_t*)(parameter + 0xec);
					out.color2 = *(const uint32_t*)(parameter + 0xf8);
					out.color3 = *(const uint32_t*)(parameter + 0x104);
					out.combatPower = *(const float*)(parameter + 0x110);

					out.life = *(const float*)(parameter + 0x128);
					out.lifeMaxBase = *(const float*)(parameter + 0x134);
					out.lifeInjured = *(const float*)(parameter + 0x140);
					out.lifeMaxMod = *(const float*)(parameter + 0x14c);

					copyEslString(parameter + 0x14, out.name, _countof(out.name));
					copyEslString(parameter + 0x11c, out.standStyle, _countof(out.standStyle));

					// Title manager: selected title (+0x10), applied time (+0x18), option title (+0x20).
					const uintptr_t titleMgr = *(const uintptr_t*)(character + 0x98);

					if (titleMgr != 0) {
						out.title = *(const uint16_t*)(titleMgr + 0x10);
						out.titleApplied = *(const uint64_t*)(titleMgr + 0x18);
						out.optionTitle = *(const uint16_t*)(titleMgr + 0x20);
					}

					// Mate manager: the partner name is a CStringT at +0x10.
					const uintptr_t mateMgr = *(const uintptr_t*)(character + 0x9c);

					if (mateMgr != 0) {
						copyEslString(mateMgr + 0x10, out.mateName, _countof(out.mateName));
					}

					// Conditions: the same flag test the client's IsIn does.
					const uintptr_t conditionMgr = *(const uintptr_t*)(character + 0xa4);

					if (conditionMgr != 0 && g_conditionIsIn != nullptr) {
						for (int i = 0; i < conditionCount; ++i) {
							if (g_conditionIsIn((const void*)conditionMgr, i)) {
								out.conditions[i >> 6] |= (1ULL << (i & 63));
							}
						}
					}

					// Equipped items: the character's equipment appearance records.
					const uintptr_t equipment = *(const uintptr_t*)(character + 0x19c);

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
		// core::IPropEntity: +0x0C entity name (CStringT), +0x6D fixed altitude flag,
		// +0x78 class id, +0x7C region, +0x80 X, +0x84 altitude, +0x88 Y, +0x8C direction,
		// +0x90 scale, +0x94..+0xB7 the nine colors, +0x50 state name (CStringT),
		// +0xC0 title key (CStringT). These are the same fields GetAppearance (SPropAppearance)
		// and GetCurStateName/GetColor/GetEntityAltitude read.
		//
		bool readProp(uintptr_t prop, uint64_t id, RawProp& out) {
			bool ok = true;

			out.id = id;
			out.name[0] = L'\0';
			out.title[0] = L'\0';
			out.state[0] = L'\0';
			memset(out.colors, 0, sizeof(out.colors));

			__try {
				out.classId = *(const uint32_t*)(prop + 0x78);
				out.region = *(const uint32_t*)(prop + 0x7c);
				out.x = *(const float*)(prop + 0x80);
				out.altitude = *(const float*)(prop + 0x84);
				out.y = *(const float*)(prop + 0x88);
				out.direction = *(const float*)(prop + 0x8c);
				out.scale = *(const float*)(prop + 0x90);

				for (int i = 0; i < 9; ++i) {
					out.colors[i] = *(const uint32_t*)(prop + 0x94 + i * 4);
				}

				out.fixedAltitude = *(const uint8_t*)(prop + 0x6D);

				copyEslString(prop + 0x0c, out.name, _countof(out.name));
				copyEslString(prop + 0x50, out.state, _countof(out.state));
				copyEslString(prop + 0xc0, out.title, _countof(out.title));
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
					uintptr_t node = *(const uintptr_t*)(factory + 0x28);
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

		// In-order successor of an stlport RB tree node (node +4 parent, +8 left, +C right),
		// the same traversal the client's own tree iteration uses.
		uintptr_t treeNext(uintptr_t node) {
			uintptr_t right = *(const uintptr_t*)(node + 0x0c);

			if (right == 0) {
				uintptr_t parent = *(const uintptr_t*)(node + 0x04);

				if (node == *(const uintptr_t*)(parent + 0x0c)) {
					do {
						node = parent;
						parent = *(const uintptr_t*)(node + 0x04);
					} while (node == *(const uintptr_t*)(parent + 0x0c));
				}

				if (*(const uintptr_t*)(node + 0x0c) == parent) {
					parent = node;
				}

				return parent;
			}

			uintptr_t left = *(const uintptr_t*)(right + 0x08);

			if (left != 0) {
				do {
					right = left;
					left = *(const uintptr_t*)(left + 0x08);
				} while (left != 0);
			}

			return right;
		}

		// Walks every area's prop tree of the current region into OUT. Plain data only.
		bool collectProps(uintptr_t worldBlock, PropRef* out, int capacity, int& count) {
			bool ok = true;
			count = 0;

			__try {
				const uintptr_t world = *(const uintptr_t*)worldBlock;

				if (world != 0) {
					const uintptr_t terrain = *(const uintptr_t*)(world + 0x0c);
					const uintptr_t region = terrain != 0 ? *(const uintptr_t*)(terrain + 0x140) : 0;
					const uintptr_t head = region != 0 ? *(const uintptr_t*)(region + 0xd0) : 0;

					if (head != 0) {
						for (uintptr_t node = head; node != 0 && count < capacity; node = *(const uintptr_t*)node) {
							const uintptr_t area = *(const uintptr_t*)(node + 0x10);

							if (area == 0) {
								continue;
							}

							const uintptr_t context = *(const uintptr_t*)(area + 0x0c);

							if (context == 0) {
								continue;
							}

							const uintptr_t header = context + 0x90;
							uintptr_t treeNode = *(const uintptr_t*)(context + 0x98);
							int guard = 0;

							while (treeNode != 0 && treeNode != header && count < capacity && guard++ < 20000) {
								PropRef& ref = out[count];
								ref.id = *(const uint64_t*)(treeNode + 0x10);
								ref.pointer = *(const uintptr_t*)(treeNode + 0x18);

								if (ref.pointer != 0) {
									++count;
								}

								treeNode = treeNext(treeNode);
							}
						}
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
			g_factoryBlock = (uintptr_t)GetProcAddress(pleione, "?s_pInstanceBlock@?$TSingleton@VCFactory@pleione@@@esl@@0PAEA");
			g_worldBlock = (uintptr_t)GetProcAddress(pleione, "?s_pInstanceBlock@?$TSingleton@VCWorld@pleione@@@esl@@0PAEA");
		}

		if (auto esl = GetModuleHandleA("ESL.dll")) {
			g_eslStringContent = (EslStringContentFn)GetProcAddress(esl,
				"?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QBEPB_WXZ");
		}

		if (auto standard = GetModuleHandleA("Standard.dll")) {
			g_conditionIsIn = (ConditionIsInFn)GetProcAddress(standard, "?IsIn@IConditionMgr@core@@QBE_NW4ECharacterCondition@@@Z");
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
