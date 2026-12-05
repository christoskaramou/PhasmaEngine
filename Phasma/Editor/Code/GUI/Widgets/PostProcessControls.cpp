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
            T(ImGui::SliderInt(ui::LabelAbove("Samples##SSAO"), &pp.ssao_samples, 4, 64));
            Hint("ssao_samples");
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
            T(ImGui::SliderInt(ui::LabelAbove("Slices##GTAO"), &pp.gtao_slices, 1, 8));
            Hint("gtao_slices");
            T(ImGui::SliderInt(ui::LabelAbove("Steps##GTAO"), &pp.gtao_steps, 1, 8));
            Hint("gtao_steps");
            T(ImGui::Checkbox("Multi-Bounce AO##GTAO", &pp.gtao_multi_bounce));
            Hint("gtao_multi_bounce");
            T(ImGui::Checkbox("Bent Normals##GTAO", &pp.gtao_bent_normals));
            Hint("gtao_bent_normals");
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("SSR", &pp.ssr));
        Hint("ssr");

        T(ImGui::Checkbox("FXAA", &pp.fxaa));
        Hint("fxaa");
        T(ImGui::Checkbox("TAA", &pp.taa));
        Hint("taa");
        if (pp.taa)
        {
            ImGui::Indent(16.0f);
            T(ImGui::Checkbox("CAS Sharpening", &pp.cas_sharpening));
            Hint("cas_sharpening");
            if (pp.cas_sharpening)
            {
                T(ImGui::SliderFloat(ui::LabelAbove("Sharpness##CAS"), &pp.cas_sharpness, 0.0f, 1.0f));
                Hint("cas_sharpness");
            }
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("Tonemapping", &pp.tonemapping));
        Hint("tonemapping");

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
            ImGui::Unindent(16.0f);
        }

        T(ImGui::Checkbox("Depth of Field", &pp.dof));
        Hint("dof");
        if (pp.dof)
        {
            ImGui::Indent(16.0f);
            T(ImGui::DragFloat(ui::LabelAbove("Max Blur Radius (px)##DOF"), &pp.dof_blur_range, 0.1f, 0.5f, 256.0f));
            Hint("dof_blur_range");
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
            T(ImGui::SliderInt(ui::LabelAbove("Samples##MB"), &pp.motion_blur_samples, 2, 32));
            Hint("motion_blur_samples");
            ImGui::Unindent(16.0f);
        }

        return changed;
    }
} // namespace pe
