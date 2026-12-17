#include "PostProcessControls.h"
#include "GUI/Helpers.h"
#include "PipelineControls.h"

namespace pe
{
    bool DrawPostProcessControls(PostProcessProfile &pp)
    {
        bool changed = false;
        auto T = [&](bool c)
        {
            changed = changed || c;
        };
        auto Hint = [](std::string_view key)
        {
            if (const char *tip = PipelineSettingTooltip(key))
                ui::ItemTooltip(tip);
        };

        T(ImGui::Checkbox("IBL", &pp.IBL));
        Hint("IBL");
        if (pp.IBL)
        {
            ImGui::Indent(16.0f);
            T(ImGui::DragFloat(ui::LabelAbove("IBL Intensity"), &pp.IBL_intensity, 0.01f, 0.0f, 10.0f));
            Hint("IBL_intensity");
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("SSAO", &pp.ssao));
        Hint("ssao");
        if (pp.ssao)
        {
            ImGui::Indent(16.0f);
            T(ImGui::SliderFloat(ui::LabelAbove("Radius##SSAO"), &pp.ssao_radius, 0.05f, 3.0f));
            Hint("ssao_radius");
            T(ImGui::SliderFloat(ui::LabelAbove("Intensity##SSAO"), &pp.ssao_intensity, 0.0f, 2.0f));
            Hint("ssao_intensity");
            T(ImGui::SliderFloat(ui::LabelAbove("Bias##SSAO"), &pp.ssao_bias, 0.0f, 0.2f));
            Hint("ssao_bias");
            T(ImGui::SliderFloat(ui::LabelAbove("Power##SSAO"), &pp.ssao_power, 0.25f, 4.0f));
            Hint("ssao_power");
            pp.ssao_quality = static_cast<int>(ResolveQualityTier(pp.ssao_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##SSAO"), &pp.ssao_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("ssao_quality");
            if (pp.ssao_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::SliderInt(ui::LabelAbove("Samples##SSAO"), &pp.ssao_samples, 4, 64));
                Hint("ssao_samples");
            }

            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("GTAO", &pp.gtao));
        Hint("gtao");
        if (pp.gtao)
        {
            ImGui::Indent(16.0f);
            T(ImGui::SliderFloat(ui::LabelAbove("Radius##GTAO"), &pp.gtao_radius, 0.05f, 3.0f));
            Hint("gtao_radius");
            T(ImGui::SliderFloat(ui::LabelAbove("Falloff##GTAO"), &pp.gtao_falloff, 0.05f, 0.99f));
            Hint("gtao_falloff");
            T(ImGui::SliderFloat(ui::LabelAbove("Intensity##GTAO"), &pp.gtao_intensity, 0.0f, 2.0f));
            Hint("gtao_intensity");
            T(ImGui::SliderFloat(ui::LabelAbove("Power##GTAO"), &pp.gtao_power, 0.25f, 4.0f));
            Hint("gtao_power");
            pp.gtao_quality = static_cast<int>(ResolveQualityTier(pp.gtao_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##GTAO"), &pp.gtao_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("gtao_quality");
            if (pp.gtao_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::SliderInt(ui::LabelAbove("Slices##GTAO"), &pp.gtao_slices, 1, 8));
                Hint("gtao_slices");
                T(ImGui::SliderInt(ui::LabelAbove("Steps##GTAO"), &pp.gtao_steps, 1, 8));
                Hint("gtao_steps");
            }

            T(ImGui::Checkbox("Multi-Bounce AO##GTAO", &pp.gtao_multi_bounce));
            Hint("gtao_multi_bounce");
            T(ImGui::Checkbox("Bent Normals##GTAO", &pp.gtao_bent_normals));
            Hint("gtao_bent_normals");
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("SSR", &pp.ssr));
        Hint("ssr");
        if (pp.ssr)
        {
            ImGui::Indent(16.0f);
            pp.ssr_quality = static_cast<int>(ResolveQualityTier(pp.ssr_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##SSR"), &pp.ssr_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("ssr_quality");

            if (pp.ssr_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::SliderInt(ui::LabelAbove("Max Steps##SSR"), &pp.ssr_max_steps, 5, 64,
                                   "%d", ImGuiSliderFlags_AlwaysClamp));
                Hint("ssr_max_steps");
            }

            T(ImGui::SliderFloat(ui::LabelAbove("Thickness Coefficient##SSR"), &pp.ssr_thickness,
                                 0.0001f, 0.01f, "%.5f", ImGuiSliderFlags_AlwaysClamp));
            Hint("ssr_thickness");
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("FXAA", &pp.fxaa));
        Hint("fxaa");
        if (pp.fxaa)
        {
            ImGui::Indent(16.0f);
            pp.fxaa_quality = static_cast<int>(ResolveQualityTier(pp.fxaa_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##FXAA"), &pp.fxaa_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("fxaa_quality");
            if (pp.fxaa_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::SliderInt(ui::LabelAbove("Search Steps##FXAA"), &pp.fxaa_search_steps, 0, 12));
                Hint("fxaa_search_steps");
                T(ImGui::SliderFloat(ui::LabelAbove("Subpixel##FXAA"), &pp.fxaa_subpixel, 0.0f, 1.0f));
                Hint("fxaa_subpixel");
            }

            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("TAA", &pp.taa));
        Hint("taa");
        if (pp.taa)
        {
            ImGui::Indent(16.0f);
            pp.taa_quality = static_cast<int>(ResolveQualityTier(pp.taa_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##TAA"), &pp.taa_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("taa_quality");
            if (pp.taa_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::Checkbox("3x3 Neighbourhood##TAA", &pp.taa_full_neighborhood));
                Hint("taa_full_neighborhood");
                T(ImGui::Checkbox("Bicubic History##TAA", &pp.taa_bicubic_history));
                Hint("taa_bicubic_history");
                T(ImGui::Checkbox("Variance Clipping##TAA", &pp.taa_variance_clip));
                Hint("taa_variance_clip");
                T(ImGui::Checkbox("Filtered Current Frame##TAA", &pp.taa_filtered_current));
                Hint("taa_filtered_current");
            }
            ImGui::Unindent(16.0f);
        }
        else
        {
            ImGui::Indent(16.0f);
            pp.upsample_quality = static_cast<int>(ResolveQualityTier(pp.upsample_quality));
            T(ImGui::Combo(ui::LabelAbove("Upscale Quality"), &pp.upsample_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("upsample_quality");
            if (pp.upsample_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::Combo(ui::LabelAbove("Upscale Filter"),
                               &pp.upsample_filter,
                               "Bilinear\0Catmull-Rom\0Lanczos-2\0Edge-Adaptive\0"));
                Hint("upsample_filter");
            }
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("CAS Sharpening", &pp.cas_sharpening));
        Hint("cas_sharpening");
        if (pp.cas_sharpening)
        {
            ImGui::Indent(16.0f);
            T(ImGui::SliderFloat(ui::LabelAbove("Sharpness##CAS"), &pp.cas_sharpness, 0.0f, 1.0f));
            Hint("cas_sharpness");
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("Tonemapping", &pp.tonemapping));
        Hint("tonemapping");
        T(ImGui::SliderFloat(ui::LabelAbove("Exposure (EV)"), &pp.exposure_ev, -8.0f, 8.0f));
        Hint("exposure_ev");

        T(ImGui::Checkbox("Auto Exposure", &pp.auto_exposure));
        Hint("auto_exposure");
        if (pp.auto_exposure)
        {
            ImGui::Indent(16.0f);
            int tier = static_cast<int>(ResolveQualityTier(pp.auto_exposure_quality));
            if (ImGui::Combo(ui::LabelAbove("Quality##Exposure"), &tier, "Low\0Medium\0High\0Ultra\0Custom\0"))
            {
                pp.auto_exposure_quality = tier;
                changed = true;
            }

            Hint("auto_exposure_quality");
            const auto effective = EffectiveAutoExposure(pp);
            constexpr auto flags = ImGuiSliderFlags_AlwaysClamp;
            if (tier == static_cast<int>(QualityTier::Custom))
            {
                int stride = effective.stride;
                if (ImGui::SliderInt(ui::LabelAbove("Stride##Exposure"), &stride, 1, 16, "%d px", flags))
                {
                    pp.auto_exposure_stride = stride;
                    changed = true;
                }

                Hint("auto_exposure_stride");
            }

            const auto slider = [&](const char *label, float &field, float value, float low, float high)
            {
                if (ImGui::SliderFloat(ui::LabelAbove(label), &value, low, high, "%.2f", flags))
                {
                    field = value;
                    changed = true;
                }
            };

            slider("Low Percentile (%)", pp.auto_exposure_low_percent, effective.lowPercent, 0.f, 99.f);
            Hint("auto_exposure_low_percent");
            slider("High Percentile (%)", pp.auto_exposure_high_percent, effective.highPercent, effective.lowPercent + 1.f, 100.f);
            Hint("auto_exposure_high_percent");
            slider("Minimum (EV)", pp.auto_exposure_min_ev, effective.minEV, -16.f, 16.f);
            Hint("auto_exposure_min_ev");
            slider("Maximum (EV)", pp.auto_exposure_max_ev, effective.maxEV, effective.minEV, 16.f);
            Hint("auto_exposure_max_ev");
            slider("Brighten (EV/s)", pp.auto_exposure_brighten, effective.brighten, 0.01f, 20.f);
            Hint("auto_exposure_brighten");
            slider("Darken (EV/s)", pp.auto_exposure_darken, effective.darken, 0.01f, 20.f);
            Hint("auto_exposure_darken");
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("Color Grading", &pp.color_grading));
        Hint("color_grading");
        if (pp.color_grading)
        {
            // lift/gamma/gain r,g,b are stored contiguously so DragFloat3 edits each triplet.
            ImGui::Indent(16.0f);
            T(ImGui::DragFloat3(ui::LabelAbove("Lift##CG"), &pp.color_grading_lift_r, 0.01f, -1.0f, 1.0f));
            ui::ItemTooltip("Shadow (dark-tone) RGB offset.");
            T(ImGui::DragFloat3(ui::LabelAbove("Gamma##CG"), &pp.color_grading_gamma_r, 0.01f, 0.05f, 4.0f));
            ui::ItemTooltip("Midtone RGB power adjustment.");
            T(ImGui::DragFloat3(ui::LabelAbove("Gain##CG"), &pp.color_grading_gain_r, 0.01f, 0.0f, 4.0f));
            ui::ItemTooltip("Highlight (bright-tone) RGB multiplier.");
            T(ImGui::SliderFloat(ui::LabelAbove("Saturation##CG"), &pp.color_grading_saturation, 0.0f, 2.0f));
            Hint("color_grading_saturation");
            T(ImGui::SliderFloat(ui::LabelAbove("Contrast##CG"), &pp.color_grading_contrast, 0.0f, 2.0f));
            Hint("color_grading_contrast");
            T(ImGui::SliderFloat(ui::LabelAbove("Intensity##CG"), &pp.color_grading_intensity, 0.0f, 1.0f));
            Hint("color_grading_intensity");
            char maskBuf[256];
            snprintf(maskBuf, sizeof(maskBuf), "%s", pp.color_grading_mask.c_str());
            if (ImGui::InputText(ui::LabelAbove("Strength Mask##CG"), maskBuf, sizeof(maskBuf)))
            {
                pp.color_grading_mask = maskBuf;
                T(true);
            }
            Hint("color_grading_mask");

            char lutBuf[256];
            snprintf(lutBuf, sizeof(lutBuf), "%s", pp.color_grading_lut.c_str());
            if (ImGui::InputText(ui::LabelAbove("Display LUT##CG"), lutBuf, sizeof(lutBuf)))
            {
                pp.color_grading_lut = lutBuf;
                T(true);
            }
            ui::ItemTooltip("Assets-relative RGB PNG strip: N*N by N, red across, green down, blue slices.");
            T(ImGui::SliderFloat(ui::LabelAbove("LUT Blend##CG"), &pp.color_grading_lut_blend, 0.0f, 1.0f));
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("Bloom", &pp.bloom));
        Hint("bloom");
        if (pp.bloom)
        {
            ImGui::Indent(16.0f);
            T(ImGui::SliderFloat(ui::LabelAbove("Strength##Bloom"), &pp.bloom_strength, 0.01f, 10.f));
            Hint("bloom_strength");
            T(ImGui::SliderFloat(ui::LabelAbove("Range##Bloom"), &pp.bloom_range, 0.1f, 20.f));
            Hint("bloom_range");
            pp.bloom_quality = static_cast<int>(ResolveQualityTier(pp.bloom_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##Bloom"), &pp.bloom_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("bloom_quality");
            if (pp.bloom_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::SliderInt(ui::LabelAbove("Levels##Bloom"), &pp.bloom_levels, 2, 4));
                Hint("bloom_levels");
            }

            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("Depth of Field", &pp.dof));
        Hint("dof");
        if (pp.dof)
        {
            ImGui::Indent(16.0f);
            T(ImGui::DragFloat(ui::LabelAbove("Max Blur Radius (px)##DOF"), &pp.dof_blur_range, 0.1f, 0.5f, 256.0f));
            Hint("dof_blur_range");
            pp.dof_quality = static_cast<int>(ResolveQualityTier(pp.dof_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##DOF"), &pp.dof_quality, "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("dof_quality");
            if (pp.dof_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::SliderInt(ui::LabelAbove("Samples##DOF"), &pp.dof_samples, 16, 256));
                Hint("dof_samples");
            }

            ImGui::TextDisabled("Aperture and focus: the camera's Lens.");
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("Motion Blur", &pp.motion_blur));
        Hint("motion_blur");
        if (pp.motion_blur)
        {
            ImGui::Indent(16.0f);
            T(ImGui::SliderFloat(ui::LabelAbove("Strength##MB"), &pp.motion_blur_strength, 0.01f, 1.f));
            Hint("motion_blur_strength");
            pp.motion_blur_quality = static_cast<int>(ResolveQualityTier(pp.motion_blur_quality));
            T(ImGui::Combo(ui::LabelAbove("Quality##MB"),
                           &pp.motion_blur_quality,
                           "Low\0Medium\0High\0Ultra\0Custom\0"));
            Hint("motion_blur_quality");
            if (pp.motion_blur_quality == static_cast<int>(QualityTier::Custom))
            {
                T(ImGui::SliderInt(ui::LabelAbove("Samples##MB"), &pp.motion_blur_samples, 2, 32));
                Hint("motion_blur_samples");
            }

            ImGui::Unindent(16.0f);
        }

        return changed;
    }
} // namespace pe
