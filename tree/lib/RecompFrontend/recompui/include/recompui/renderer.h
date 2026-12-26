#pragma once

#include <unordered_set>
#include <filesystem>

#include "common/rt64_user_configuration.h"
#include "common/rt64_own_view.h"
#include "ultramodern/renderer_context.hpp"
#include "librecomp/config.hpp"
#include "librecomp/mods.hpp"

namespace RT64 {
    struct Application;
}

namespace recompui {
    namespace renderer {
        inline const std::string special_option_texture_pack_enabled = "_recomp_texture_pack_enabled";

        class RT64Context final : public ultramodern::renderer::RendererContext {
        public:
            ~RT64Context() override;
            RT64Context(uint8_t *rdram, ultramodern::renderer::WindowHandle window_handle, ultramodern::renderer::PresentationMode presentation_mode, bool developer_mode);

            bool valid() override { return static_cast<bool>(app); }

            bool update_config(const ultramodern::renderer::GraphicsConfig &old_config, const ultramodern::renderer::GraphicsConfig &new_config) override;

            void enable_instant_present() override;
            void send_dl(const OSTask *task) override;
            void send_dummy_workload(uint32_t fb_address) override;
            void update_screen() override;
            void redraw_cached() override;
            void shutdown() override;
            uint32_t get_display_framerate() const override;
            float get_resolution_scale() const override;
            bool writes_guest_memory() const override;
            void guest_memory_writes(uint64_t &calls, uint64_t &bytes) const override;

        private:
            std::unique_ptr<RT64::Application> app;
            std::unordered_set<std::string> enabled_texture_packs;
            std::unordered_set<std::string> secondary_disabled_texture_packs;
            uint32_t last_refresh_rate = 0;

            void check_texture_pack_actions();
            void check_refresh_rate_changes();
        };

        std::unique_ptr<ultramodern::renderer::RendererContext> create_render_context(uint8_t *rdram, ultramodern::renderer::WindowHandle window_handle, ultramodern::renderer::PresentationMode presentation_mode, bool developer_mode);

        RT64::UserConfiguration::Antialiasing RT64MaxMSAA();
        bool RT64SamplePositionsSupported();
        bool RT64HighPrecisionFBEnabled();

        // Own view: show the tagged local view of a split-screen frame instead of the whole frame (presentation only, see
        // lib/rt64/src/common/rt64_own_view.h). The settings take effect with the next display list; any thread may call.
        struct OwnViewStatus {
            uint64_t view_frames = 0;
            uint64_t whole_frames = 0;
            uint64_t held_frames = 0;   // of view_frames: the view drew nothing and kept its last rectangle
            float rect[4] = {};  // last local view as fractions of the frame: left, top, right, bottom
            float zoom = 1.0f;
            unsigned scale = 1;
            unsigned skipped_draws = 0; // draw calls left out of the last frame shown as the view
            unsigned moved_draws = 0;   // rectangles of whole-frame sections moved into the view in that frame
        };
        void set_own_view(const RT64::OwnViewSettings& settings);
        OwnViewStatus own_view_status();

        void trigger_texture_pack_update();
        void enable_texture_pack(const recomp::mods::ModContext& context, const recomp::mods::ModHandle& mod);
        void disable_texture_pack(const recomp::mods::ModHandle& mod);
        void secondary_enable_texture_pack(const std::string& mod_id);
        void secondary_disable_texture_pack(const std::string& mod_id);

        // Texture pack enable option. Must be an enum with two options.
        // The first option is treated as disabled and the second option is treated as enabled.
        bool is_texture_pack_enable_config_option(const recomp::config::ConfigOption& option, bool show_errors);
    }
}
