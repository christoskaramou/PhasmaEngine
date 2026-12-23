#pragma once

namespace pe
{
    class CommandBuffer;
    class Descriptor;
    class Image;
    class PassInfo;

    // A Hi-Z depth pyramid (R32F, full mip chain) and the descriptor sets that build it. Each texel holds the farthest
    // depth of the pixels it covers: reverse-Z, so the minimum.
    //
    // The whole pyramid stays in one GENERAL / UNORDERED_ACCESS state for the entire build (previous level read as a
    // storage image, next level written as a storage image, ordered by a memory barrier) so it never needs
    // per-subresource layout transitions, which the DX12 backend cannot express.
    class HiZPyramid
    {
    public:
        // The render target `name`, created at render scale on first use.
        void Acquire(const char *name);
        void Forget() { m_image = nullptr; }
        void UpdateDescriptors(Image *depth, const std::string &name);
        void DestroyDescriptors();

        // Records the copy of `depth` into mip 0 and every reduction after it.
        void Build(CommandBuffer *cmd, const Image &depth, PassInfo &copyPass, PassInfo &reducePass);

        Image *GetImage() const { return m_image; }
        bool IsReady() const { return m_image && m_copySet; }

        // The pipelines of Build: depth sampled into mip 0, then mip i - 1 into mip i.
        static void RebuildPipelines(PassInfo &copyPass, PassInfo &reducePass, const std::string &namePrefix);

    private:
        Image *m_image = nullptr;
        Descriptor *m_copySet = nullptr;        // {sampled depth, storage mip 0}
        std::vector<Descriptor *> m_reduceSets; // {storage mip i, storage mip i + 1}
    };
} // namespace pe
