#pragma once

#include <cstdint>
#include <vector>

#include <Windows.h>
#include <d3d9.h>

namespace kanan {
    // Drawing on the ground in the game's 3D view, shared by the mods that do it (Skill Range,
    // Hurtboxes), and the game functions they need: your character, characters around you, where
    // they stand, and how big the game considers them.
    //
    // Everything is drawn by Kanan right after the game draws the marks on the ground (pleione::
    // CRendererContext::_RenderTerrainDecal): it uses the game's camera, follows the game's terrain
    // height (without climbing walls), and counts as a little nearer the camera than the ground, so
    // bumps of the ground don't cut into it but characters and objects in front of it cover it.
    namespace ground {
        // Finds the game functions; false if any is missing (it's logged).
        bool init();

        // Your character's id, and your character (or 0, null).
        uint64_t localId();
        void* localCharacter();
        // Whether a character id is a pet's (ICharacter::IsStaticPet).
        bool isPet(uint64_t id);

        // Where a character's model stands (its feet, on the ground).
        bool feetPosition(void* character, float& x, float& y, float& z);

        // The camera the main 3D view draws with (pleione::camera*), or 0.
        void* mainCamera();

        // The main 3D scene camera's view-projection matrix (row-major 4x4 as Direct3D uses it).
        bool viewProjectionMatrix(float (&out)[16]);
        // Projects a 3D world point into screen pixels (width x height, or the active D3D9 viewport
        // when width/height are <= 0). False if behind the camera or if the camera is unavailable.
        bool worldToScreen(float wx, float wy, float wz, float& sx, float& sy,
            float width = 0.0f, float height = 0.0f, float* outDepth = nullptr);

        // A character's attack size: its race's attack range times its body scale (156 for most
        // humans), as core::stdapi_GetMeleeAttackRange works it out. 0 if it can't be had.
        float attackSize(void* character);
        // How far apart two characters of these sizes can be for a melee hit (and, plus a skill's
        // own range, for Windmill): the average when both are under 300, otherwise the larger.
        float meleeReach(float mySize, float theirSize);

        // Whether a character is dead.
        bool isDead(void* character);
        // Whether you (me) can attack a character, as the game decides before a click attacks
        // (ICharacter::IsHittableEnemy; Basic Ghost Lock makes it yes for everyone).
        bool canAttack(void* me, uint64_t id);
        // Whether a character only exists in the client, as a copy or a stand-in: a Demigod afterimage,
        // a Ninja or warp clone, a dummy (the same check as EntityHP's labels). id is its id.
        bool isClientOnly(uint64_t id, void* character);

        // A character by its id (or null).
        void* findCharacter(uint64_t id);
        // The character under the mouse (set by the game's cursor check, see ShiftPetAttack), or 0 if
        // none (or not seen lately).
        void setHoveredCharacter(uint64_t id);
        uint64_t hoveredCharacter();
        // Who a character is aiming at, or else attacking (0 if neither).
        uint64_t targetOf(void* character);
        // The game using the loaded skill on a target (set by its handler, see ShiftPetAttack): the
        // target (a character, or a spot on the ground: see spotOf) and when (0 if never).
        void setSkillUse(uint64_t target);
        uint32_t lastSkillUse(uint64_t& target);
        // Where a target that's a spot on the ground is (false for anything else).
        bool spotOf(uint64_t target, float& x, float& z);
        // The ground's height at x, z (nearHeight: about how high it is, used when it can't be had).
        float heightAt(float x, float z, float nearHeight);

        // The characters the game knows of around you (as the game's own character manager lists
        // them). Fills up to max and gives how many.
        struct CharacterEntry {
            uint64_t id;
            void* character;
        };

        int listCharacters(CharacterEntry* out, int max);

        // A disc on the ground: its rim (outer then inner edge, per step around) and its inside (rings
        // from the middle out, per step around), as points x, height, z.
        struct Disc {
            std::vector<float> rim;
            std::vector<float> fill;
            int steps{ 0 };
            int fillRings{ 0 };
            float x{ 0.0f };
            float z{ 0.0f };
            float radius{ 0.0f };
            float width{ 0.0f };
        };

        // Lays a disc on the ground around x, z (y: the feet there), walking out from the middle so it
        // goes into walls instead of climbing them. steps: how many steps around.
        void buildDisc(Disc& disc, float x, float y, float z, float radius, float width, int steps);

        // Flat pieces on the ground: four corners (x, height, z) each, the first two one edge and the
        // last two the other.
        struct Quads {
            std::vector<float> corners;
            float x{ 0.0f };
            float z{ 0.0f };
            float size{ 0.0f };
            float thickness{ 0.0f };
        };

        // Lays an X on the ground at x, z (y: the feet there): two bars size long from the middle each
        // way, thickness wide, following the ground.
        void buildCross(Quads& cross, float x, float y, float z, float size, float thickness);
        // Lays a straight strip on the ground from x0, z0 (y0: the feet there) to x1, z1, halfWidth to
        // each side, following the ground.
        void buildStrip(Quads& strip, float x0, float y0, float z0, float x1, float z1, float halfWidth);
        // Forgets the remembered ground heights (after a jump far away or a map change).
        void forgetHeights();

        // What covers a shape: Ground (characters and objects in front of it, but not bumps of the ground
        // across a big ring), Close (for small shapes under a character: their models and equipment
        // cover it reliably), or Over (nothing: it's drawn over everything).
        enum class Depth {
            Ground,
            Close,
            Over,
        };

        // Draws discs for one frame: the main view's camera and the drawing states are set up by
        // begin, and put back by end.
        class Painter {
        public:
            Painter() = default;
            ~Painter();

            bool begin();
            // A disc, moved by dx, dz. Each pixel is coloured once per disc.
            void draw(const Disc& disc, float dx, float dz, DWORD rimColor, DWORD fillColor,
                Depth depth = Depth::Ground);
            // Flat pieces, moved by dx, dz. Each pixel is coloured once per call.
            void draw(const Quads& quads, float dx, float dz, DWORD color, Depth depth = Depth::Ground);
            void end();

        private:
            // Draws what addQuads gives (it's called with a function taking a quad's corners and
            // colour), moved by dx, dz.
            template <typename AddQuads>
            void drawShape(float dx, float dz, Depth depth, AddQuads&& addQuads);

            IDirect3DDevice9* m_device{ nullptr };
            bool m_isImGui{ false };
            IDirect3DStateBlock9* m_saved{ nullptr };
            D3DVIEWPORT9 m_viewport{};
            float m_matrix[16]{};
            float m_depthA{ 0.0f };
            float m_depthB{ 0.0f };
            bool m_hasStencil{ false };
        };

        // Something that draws on the ground each frame.
        class Drawer {
        public:
            virtual ~Drawer() = default;

            // Whether there's anything to draw this frame (no camera or drawing states are set up
            // when nothing has).
            virtual bool wantsToDraw() = 0;
            virtual void drawGround(Painter& painter) = 0;
        };

        // Adds or removes a drawer; the game's ground drawing is hooked while there are any. False if
        // it couldn't be hooked.
        bool addDrawer(Drawer* drawer);
        void removeDrawer(Drawer* drawer);

        // Counts frames (call from a mod's onFrame), so the ground is drawn once a frame.
        void onFrame();

        // 701.1: the shapes are collected while the game draws its scene and painted here, onto
        // ImGui's background draw list. Call once per ImGui frame after ImGui::NewFrame().
        void drawToImGui();

        // Converts a colour (r, g, b, a from 0 to 1, alpha times fill) for drawing.
        DWORD color(const float (&rgba)[4], float alphaScale = 1.0f);

        // Gives back the triangle buffer (when nothing is drawing).
        void releaseBuffers();
    }
}
