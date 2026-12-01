#ifdef PE_AUDIO

#include "AudioSystem.h"
#include "Project/ProjectSelection.h"
#include "Camera/Camera.h"
#include "Scene/SceneAccess.h"
#include "Scene/Scene.h"
#include "Scene/SceneNode.h"

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#if defined(PE_WEB)
#include <emscripten.h>

// Whether audio can play: a page starts miniaudio's AudioContexts suspended until its first click or key press. After
// that gesture the context is resuming, and a sound asked for in the meantime plays a moment late rather than never.
// The body is JavaScript; clang-format would split its => into "= >".
// clang-format off
EM_JS(int, PeWebAudioUnlocked, (), {
    const devices = window.miniaudio ? window.miniaudio.devices : [];
    const running = devices.some((device) => device && device.webaudio && device.webaudio.state === "running");
    const gesture = navigator.userActivation ? navigator.userActivation.hasBeenActive : true;
    return running || gesture ? 1 : 0;
});
// clang-format on
#endif

namespace pe
{
    namespace
    {
        // A one-shot started while the browser holds audio back waits at its first frame, so every one of them would
        // play at once on the first click or key press. They are dropped instead; music and sources still wait.
        bool OneShotsHeldBack()
        {
#if defined(PE_WEB)
            return !PeWebAudioUnlocked();
#else
            return false;
#endif
        }

        // miniaudio VFS that serves game-pack audio from memory and delegates everything else
        // to the stock file IO. Installed unconditionally; without a pack every open falls through.
        struct PackVfs
        {
            ma_vfs_callbacks cb{};
            ma_default_vfs fallback{};
        };

        struct PackVfsFile
        {
            std::string data; // packed payload; empty data + fallback handle = loose file
            size_t cursor = 0;
            ma_vfs_file fallback = nullptr;
        };

        ma_vfs *FallbackVfs(ma_vfs *pVFS)
        {
            return reinterpret_cast<ma_vfs *>(&reinterpret_cast<PackVfs *>(pVFS)->fallback);
        }

        ma_result PackVfsOpen(ma_vfs *pVFS, const char *pFilePath, ma_uint32 openMode, ma_vfs_file *pFile)
        {
            if ((openMode & MA_OPEN_MODE_READ) != 0 && IsGamePackManagedAsset(pFilePath))
            {
                std::optional<std::string> data = ReadGamePackAsset(pFilePath);
                if (!data)
                    return MA_DOES_NOT_EXIST;
                auto *file = new PackVfsFile();
                file->data = std::move(*data);
                *pFile = file;
                return MA_SUCCESS;
            }

            ma_vfs_file inner = nullptr;
            const ma_result result = ma_vfs_open(FallbackVfs(pVFS), pFilePath, openMode, &inner);
            if (result != MA_SUCCESS)
                return result;
            auto *file = new PackVfsFile();
            file->fallback = inner;
            *pFile = file;
            return MA_SUCCESS;
        }

        ma_result PackVfsClose(ma_vfs *pVFS, ma_vfs_file file)
        {
            auto *f = static_cast<PackVfsFile *>(file);
            const ma_result result = f->fallback ? ma_vfs_close(FallbackVfs(pVFS), f->fallback) : MA_SUCCESS;
            delete f;
            return result;
        }

        ma_result PackVfsRead(ma_vfs *pVFS, ma_vfs_file file, void *pDst, size_t sizeInBytes, size_t *pBytesRead)
        {
            auto *f = static_cast<PackVfsFile *>(file);
            if (f->fallback)
                return ma_vfs_read(FallbackVfs(pVFS), f->fallback, pDst, sizeInBytes, pBytesRead);

            const size_t remaining = f->data.size() - std::min(f->cursor, f->data.size());
            const size_t count = std::min(sizeInBytes, remaining);
            std::memcpy(pDst, f->data.data() + f->cursor, count);
            f->cursor += count;
            if (pBytesRead)
                *pBytesRead = count;
            return count < sizeInBytes ? MA_AT_END : MA_SUCCESS;
        }

        ma_result PackVfsSeek(ma_vfs *pVFS, ma_vfs_file file, ma_int64 offset, ma_seek_origin origin)
        {
            auto *f = static_cast<PackVfsFile *>(file);
            if (f->fallback)
                return ma_vfs_seek(FallbackVfs(pVFS), f->fallback, offset, origin);

            ma_int64 base = 0;
            if (origin == ma_seek_origin_current)
                base = static_cast<ma_int64>(f->cursor);
            else if (origin == ma_seek_origin_end)
                base = static_cast<ma_int64>(f->data.size());
            const ma_int64 target = base + offset;
            if (target < 0 || target > static_cast<ma_int64>(f->data.size()))
                return MA_BAD_SEEK;
            f->cursor = static_cast<size_t>(target);
            return MA_SUCCESS;
        }

        ma_result PackVfsTell(ma_vfs *pVFS, ma_vfs_file file, ma_int64 *pCursor)
        {
            auto *f = static_cast<PackVfsFile *>(file);
            if (f->fallback)
                return ma_vfs_tell(FallbackVfs(pVFS), f->fallback, pCursor);
            *pCursor = static_cast<ma_int64>(f->cursor);
            return MA_SUCCESS;
        }

        ma_result PackVfsInfo(ma_vfs *pVFS, ma_vfs_file file, ma_file_info *pInfo)
        {
            auto *f = static_cast<PackVfsFile *>(file);
            if (f->fallback)
                return ma_vfs_info(FallbackVfs(pVFS), f->fallback, pInfo);
            pInfo->sizeInBytes = f->data.size();
            return MA_SUCCESS;
        }

        ma_result PackVfsWrite(ma_vfs *pVFS, ma_vfs_file file, const void *pSrc, size_t sizeInBytes, size_t *pBytesWritten)
        {
            auto *f = static_cast<PackVfsFile *>(file);
            if (f->fallback)
                return ma_vfs_write(FallbackVfs(pVFS), f->fallback, pSrc, sizeInBytes, pBytesWritten);
            return MA_NOT_IMPLEMENTED;
        }

        PackVfs s_packVfs{};
        ma_resource_manager *s_resourceManager = nullptr;
    } // namespace

    AudioSystem::~AudioSystem()
    {
        Destroy();
    }

    void AudioSystem::Init(CommandBuffer *)
    {
        ma_default_vfs_init(&s_packVfs.fallback, nullptr);
        s_packVfs.cb.onOpen = PackVfsOpen;
        s_packVfs.cb.onClose = PackVfsClose;
        s_packVfs.cb.onRead = PackVfsRead;
        s_packVfs.cb.onWrite = PackVfsWrite;
        s_packVfs.cb.onSeek = PackVfsSeek;
        s_packVfs.cb.onTell = PackVfsTell;
        s_packVfs.cb.onInfo = PackVfsInfo;

        ma_resource_manager_config rmConfig = ma_resource_manager_config_init();
        rmConfig.decodedFormat = ma_format_f32;
        rmConfig.pVFS = reinterpret_cast<ma_vfs *>(&s_packVfs);
#if PE_THREADPOOL_INLINE
        // No threads in the browser build: no job threads, and Update processes the queued load and stream jobs.
        rmConfig.flags |= MA_RESOURCE_MANAGER_FLAG_NO_THREADING;
        rmConfig.jobThreadCount = 0;
#endif
        s_resourceManager = new ma_resource_manager();
        if (ma_resource_manager_init(&rmConfig, s_resourceManager) != MA_SUCCESS)
        {
            PE_ERROR("[Audio] Failed to initialize audio resource manager");
            delete s_resourceManager;
            s_resourceManager = nullptr;
            return;
        }

        m_engine = new ma_engine();
        ma_engine_config config = ma_engine_config_init();
        config.listenerCount = 1;
        config.pResourceManager = s_resourceManager;

        ma_result result = ma_engine_init(&config, m_engine);
        if (result != MA_SUCCESS)
        {
            PE_ERROR("[Audio] Failed to initialize audio engine: %d", result);
            delete m_engine;
            m_engine = nullptr;
            ma_resource_manager_uninit(s_resourceManager);
            delete s_resourceManager;
            s_resourceManager = nullptr;
            return;
        }

        SetEnabled(true);
        m_muted = ReadRuntimeAudioMuted();
        SetMasterVolume(m_masterVolume);
        PE_INFO("[Audio] Audio engine initialized%s", m_muted ? " (muted by phasma_settings.json audio_muted)" : "");
    }

    void AudioSystem::Update()
    {
        PE_PROFILE_SCOPE("Audio System");
        if (!m_engine)
            return;

#if PE_THREADPOOL_INLINE
        while (s_resourceManager && ma_resource_manager_process_next_job(s_resourceManager) == MA_SUCCESS)
        {
        }
#endif

        CleanupFinishedSounds();
        SyncListenerToCamera();

        // Re-apply per-node source volume/pitch each frame so editing them in the inspector is live
        // (PlaySource only applies at start). Zone sounds are handled separately in SetZoneAudio.
        for (auto &st : m_states)
            if (st.sound)
            {
                ma_sound_set_volume(st.sound, st.desc.volume * (st.desc.ambient ? m_ambientVolume : m_sfxVolume));
                ma_sound_set_pitch(st.sound, st.desc.pitch);
            }

        if (Scene *scene = GetActiveScene())
            SyncSourcePositions(*scene);
    }

    void AudioSystem::Destroy()
    {
        if (!m_engine)
            return;

        StopPlayMode();
        ClearAllSources();
        m_residentClips.clear(); // the resource manager's uninit below frees their data

        for (auto &[node, zs] : m_zoneSounds)
        {
            if (zs.sound)
            {
                ma_sound_uninit(zs.sound);
                delete zs.sound;
            }
        }
        m_zoneSounds.clear();

        ma_engine_uninit(m_engine);
        delete m_engine;
        m_engine = nullptr;

        if (s_resourceManager)
        {
            ma_resource_manager_uninit(s_resourceManager);
            delete s_resourceManager;
            s_resourceManager = nullptr;
        }
    }

    // --- Fire-and-forget ---

    // A clip's data stays in the resource manager from its first play: each play used to re-open and re-read
    // the file once its last instance had ended (2-57 ms on the main thread, a gun's shot after a pause).
    void AudioSystem::KeepResident(const std::string &fullPath)
    {
        if (s_resourceManager && m_residentClips.insert(fullPath).second)
            ma_resource_manager_register_file(s_resourceManager, fullPath.c_str(), 0);
    }

    std::string AudioSystem::ResolvePath(const std::string &path) const
    {
        if (std::filesystem::path(path).is_absolute())
            return path;
        return Path::Assets + "Audio/" + path;
    }

    void AudioSystem::PlaySound(const std::string &path, float volume, float pitch)
    {
        if (!m_engine || !std::isfinite(volume) || !std::isfinite(pitch) || volume < 0.f || pitch <= 0.f)
            return;

        if (OneShotsHeldBack())
            return;

        std::string fullPath = ResolvePath(path);
        KeepResident(fullPath);
        auto *sound = new ma_sound();
        if (ma_sound_init_from_file(m_engine, fullPath.c_str(), 0, nullptr, nullptr, sound) != MA_SUCCESS)
        {
            PE_WARN("[Audio] Failed to load: %s", fullPath.c_str());
            delete sound;
            return;
        }
        ma_sound_set_volume(sound, m_sfxVolume * std::clamp(volume, 0.f, 1.f));
        ma_sound_set_pitch(sound, std::clamp(pitch, 0.25f, 4.f));
        // miniaudio spatializes every sound by default. This is the NON-positional
        // entry point, so without this the clip sits at the world origin while the
        // listener follows the camera — a top-down game with a camera 30 units out
        // then plays its whole sfx bus at roughly -30 dB. PlaySound3D opts back in.
        ma_sound_set_spatialization_enabled(sound, MA_FALSE);
        ma_sound_start(sound);
        m_fireAndForget.push_back(sound);
    }

    void AudioSystem::PlaySound3D(const std::string &path, const vec3 &pos)
    {
        if (!m_engine || OneShotsHeldBack())
            return;

        std::string fullPath = ResolvePath(path);
        KeepResident(fullPath);
        auto *sound = new ma_sound();
        if (ma_sound_init_from_file(m_engine, fullPath.c_str(), 0, nullptr, nullptr, sound) != MA_SUCCESS)
        {
            PE_WARN("[Audio] Failed to load: %s", fullPath.c_str());
            delete sound;
            return;
        }
        ma_sound_set_volume(sound, m_sfxVolume);
        ma_sound_set_spatialization_enabled(sound, MA_TRUE);
        ma_sound_set_position(sound, pos.x, pos.y, pos.z);
        ma_sound_start(sound);
        m_fireAndForget.push_back(sound);
    }

    // --- Music ---

    void AudioSystem::PlayMusic(const std::string &path)
    {
        if (!m_engine)
            return;

        StopMusic();

        std::string fullPath = ResolvePath(path);
        m_musicSound = new ma_sound();
        // Streamed: the track decodes in pages on the resource manager's job thread instead of whole (a
        // whole-file init cost a game's first combat frame ~4.5 ms). miniaudio forces WAIT_INIT on a sound, so
        // the init still waits for the file to open and its first pages to decode: measured 0.4-0.6 ms a switch
        // (stop 0.05 ms) on a desktop with loose files, 2026-10-04.
        if (ma_sound_init_from_file(m_engine, fullPath.c_str(), MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_ASYNC, nullptr, nullptr,
                                    m_musicSound) !=
            MA_SUCCESS)
        {
            PE_WARN("[Audio] Failed to load music: %s", fullPath.c_str());
            delete m_musicSound;
            m_musicSound = nullptr;
            return;
        }
        ma_sound_set_looping(m_musicSound, MA_TRUE);
        ma_sound_set_volume(m_musicSound, m_musicVolume);
        ma_sound_set_spatialization_enabled(m_musicSound, MA_FALSE);
        ma_sound_start(m_musicSound);
    }

    void AudioSystem::StopMusic()
    {
        if (m_musicSound)
        {
            ma_sound_uninit(m_musicSound);
            delete m_musicSound;
            m_musicSound = nullptr;
        }
    }

    // --- Ambient ---

    void AudioSystem::PlayAmbient(const std::string &path, float volume)
    {
        if (!m_engine)
            return;

        StopAmbient();

        std::string fullPath = ResolvePath(path);
        m_ambientSound = new ma_sound();
        if (ma_sound_init_from_file(m_engine, fullPath.c_str(), MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_ASYNC, nullptr,
                                    nullptr, m_ambientSound) != MA_SUCCESS)
        {
            PE_WARN("[Audio] Failed to load ambient: %s", fullPath.c_str());
            delete m_ambientSound;
            m_ambientSound = nullptr;
            return;
        }
        m_ambientGain = (std::isfinite(volume) && volume >= 0.0f) ? volume : 1.0f;
        ma_sound_set_looping(m_ambientSound, MA_TRUE);
        ma_sound_set_volume(m_ambientSound, m_ambientVolume * m_ambientGain);
        ma_sound_set_spatialization_enabled(m_ambientSound, MA_FALSE);
        ma_sound_start(m_ambientSound);
    }

    void AudioSystem::StopAmbient()
    {
        if (m_ambientSound)
        {
            ma_sound_uninit(m_ambientSound);
            delete m_ambientSound;
            m_ambientSound = nullptr;
        }
    }

    // --- Volume ---

    void AudioSystem::SetMasterVolume(float v)
    {
        m_masterVolume = v;
        if (m_engine)
            ma_engine_set_volume(m_engine, m_muted ? 0.0f : v);
    }

    void AudioSystem::SetMusicVolume(float v)
    {
        m_musicVolume = v;
        if (m_musicSound)
            ma_sound_set_volume(m_musicSound, v);
    }

    void AudioSystem::SetSFXVolume(float v)
    {
        m_sfxVolume = v;
    }

    void AudioSystem::SetAmbientVolume(float v)
    {
        m_ambientVolume = v;
        if (m_ambientSound)
            ma_sound_set_volume(m_ambientSound, m_ambientVolume * m_ambientGain);
    }

    void AudioSystem::SetZoneAudio(NodeId *node, const AudioSourceDesc &desc, float gain)
    {
        // Drive the zone's OWN sound (separate registry from per-node Component_Audio). gain > 0 ->
        // ensure loaded + playing + scaled; gain == 0 -> stop. Reloads when the file path changes.
        // pitch/loop/spatial honored exactly as authored.
        if (!m_engine)
            return;
        ZoneSound &zs = m_zoneSounds[node];
        if (gain > 0.0f && !desc.filePath.empty())
        {
            if (!zs.sound || zs.path != desc.filePath)
            {
                if (zs.sound)
                {
                    ma_sound_uninit(zs.sound);
                    delete zs.sound;
                    zs.sound = nullptr;
                }
                std::string fullPath = ResolvePath(desc.filePath);
                zs.sound = new ma_sound();
                if (ma_sound_init_from_file(m_engine, fullPath.c_str(), 0, nullptr, nullptr, zs.sound) != MA_SUCCESS)
                {
                    PE_WARN("[Audio] Failed to load zone audio: %s", fullPath.c_str());
                    delete zs.sound;
                    zs.sound = nullptr;
                    zs.path.clear();
                    return;
                }
                zs.path = desc.filePath;
            }
            ma_sound_set_pitch(zs.sound, desc.pitch);
            ma_sound_set_looping(zs.sound, desc.loop ? MA_TRUE : MA_FALSE);
            ma_sound_set_spatialization_enabled(zs.sound, desc.spatial ? MA_TRUE : MA_FALSE);
            ma_sound_set_volume(zs.sound, desc.volume * (desc.ambient ? m_ambientVolume : m_sfxVolume) * gain);
            if (!ma_sound_is_playing(zs.sound))
                ma_sound_start(zs.sound);
        }
        else if (zs.sound && ma_sound_is_playing(zs.sound))
        {
            ma_sound_stop(zs.sound);
            ma_sound_seek_to_pcm_frame(zs.sound, 0);
        }
    }

    // --- Per-node audio sources ---

    void AudioSystem::AddSource(Scene &scene, NodeId *node, const AudioSourceDesc &desc)
    {
        if (m_nodeToIndex.count(node))
            return;

        scene.AddComponentFlag(node, Component_Audio);

        AudioNodeState state;
        state.nodeId = node;
        state.desc = desc;

        size_t idx = m_states.size();
        m_states.push_back(std::move(state));
        m_nodeToIndex[node] = idx;
        // A scene loaded mid-session (scene.load during Play) autoplays like one present at Play.
        if (m_playMode && desc.autoplay)
            PlaySource(node);
    }

    void AudioSystem::RemoveSource(NodeId *node)
    {
        auto it = m_nodeToIndex.find(node);
        if (it == m_nodeToIndex.end())
            return;

        size_t idx = it->second;

        // Stop and clean up the sound if playing
        if (m_states[idx].sound)
        {
            ma_sound_uninit(m_states[idx].sound);
            delete m_states[idx].sound;
        }

        if (Scene *scene = GetActiveScene())
            scene->RemoveComponentFlag(node, Component_Audio);

        // Swap-and-pop
        if (idx < m_states.size() - 1)
        {
            m_states[idx] = std::move(m_states.back());
            m_nodeToIndex[m_states[idx].nodeId] = idx;
        }
        m_states.pop_back();
        m_nodeToIndex.erase(it);
    }

    AudioSourceDesc *AudioSystem::GetSourceDesc(NodeId *node)
    {
        auto it = m_nodeToIndex.find(node);
        return (it != m_nodeToIndex.end()) ? &m_states[it->second].desc : nullptr;
    }

    const AudioSourceDesc *AudioSystem::GetSourceDesc(const NodeId *node) const
    {
        auto it = m_nodeToIndex.find(node);
        return (it != m_nodeToIndex.end()) ? &m_states[it->second].desc : nullptr;
    }

    bool AudioSystem::HasSource(const NodeId *node) const
    {
        return m_nodeToIndex.count(node) > 0;
    }

    void AudioSystem::ClearAllSources()
    {
        for (auto &state : m_states)
        {
            if (state.sound)
            {
                ma_sound_uninit(state.sound);
                delete state.sound;
                state.sound = nullptr;
            }
        }
        m_states.clear();
        m_nodeToIndex.clear();
    }

    // --- Source playback ---

    void AudioSystem::PlaySource(NodeId *node)
    {
        auto it = m_nodeToIndex.find(node);
        if (it == m_nodeToIndex.end() || !m_engine)
            return;

        auto &state = m_states[it->second];
        const auto &desc = state.desc;

        // Create sound if not yet created
        if (!state.sound)
        {
            std::string fullPath = ResolvePath(desc.filePath);
            state.sound = new ma_sound();
            if (ma_sound_init_from_file(m_engine, fullPath.c_str(), 0, nullptr, nullptr, state.sound) != MA_SUCCESS)
            {
                PE_WARN("[Audio] Failed to load: %s", fullPath.c_str());
                delete state.sound;
                state.sound = nullptr;
                return;
            }
        }

        ma_sound_set_volume(state.sound, desc.volume * (desc.ambient ? m_ambientVolume : m_sfxVolume));
        ma_sound_set_pitch(state.sound, desc.pitch);
        ma_sound_set_looping(state.sound, desc.loop ? MA_TRUE : MA_FALSE);
        ma_sound_set_spatialization_enabled(state.sound, desc.spatial ? MA_TRUE : MA_FALSE);
        if (desc.spatial)
        {
            ma_sound_set_min_distance(state.sound, desc.minDistance);
            ma_sound_set_max_distance(state.sound, desc.maxDistance);
        }
        ma_sound_start(state.sound);
        state.playing = true;
    }

    void AudioSystem::StopSource(NodeId *node)
    {
        auto it = m_nodeToIndex.find(node);
        if (it == m_nodeToIndex.end())
            return;

        auto &state = m_states[it->second];
        if (state.sound)
        {
            ma_sound_stop(state.sound);
            ma_sound_seek_to_pcm_frame(state.sound, 0);
        }
        state.playing = false;
    }

    void AudioSystem::PauseSource(NodeId *node)
    {
        auto it = m_nodeToIndex.find(node);
        if (it == m_nodeToIndex.end())
            return;

        auto &state = m_states[it->second];
        if (state.sound)
            ma_sound_stop(state.sound);
        state.playing = false;
    }

    // --- Play mode ---

    void AudioSystem::StartPlayMode(Scene &scene)
    {
        m_playMode = true;
        for (auto &state : m_states)
        {
            if (state.desc.autoplay)
                PlaySource(state.nodeId);
        }
    }

    void AudioSystem::StopPlayMode()
    {
        m_playMode = false;
        // Music, ambient and one-shots that play's scripts started end with it (the editor's Stop and ESC left a
        // game's track looping in edit mode).
        StopMusic();
        StopAmbient();
        for (auto *s : m_fireAndForget)
        {
            ma_sound_uninit(s);
            delete s;
        }
        m_fireAndForget.clear();
        for (auto &state : m_states)
        {
            if (state.sound)
            {
                ma_sound_stop(state.sound);
                ma_sound_uninit(state.sound);
                delete state.sound;
                state.sound = nullptr;
            }
            state.playing = false;
        }
    }

    // --- Internal ---

    void AudioSystem::CleanupFinishedSounds()
    {
        auto it = m_fireAndForget.begin();
        while (it != m_fireAndForget.end())
        {
            if (ma_sound_at_end(*it))
            {
                ma_sound_uninit(*it);
                delete *it;
                it = m_fireAndForget.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void AudioSystem::SyncListenerToCamera()
    {
        Scene *scene = GetActiveScene();
        if (!scene || !m_engine)
            return;

        Camera *cam = scene->GetActiveCamera();
        if (!cam)
            return;

        vec3 pos = cam->GetPosition();
        vec3 fwd = cam->GetFront();
        vec3 up = cam->GetUp();

        // Negate direction to match miniaudio's handedness convention —
        // without this, left/right spatial sounds are swapped
        ma_engine_listener_set_position(m_engine, 0, pos.x, pos.y, pos.z);
        ma_engine_listener_set_direction(m_engine, 0, -fwd.x, -fwd.y, -fwd.z);
        ma_engine_listener_set_world_up(m_engine, 0, up.x, up.y, up.z);
    }

    void AudioSystem::SyncSourcePositions(Scene &scene)
    {
        for (auto &state : m_states)
        {
            if (!state.sound || !state.playing || !state.desc.spatial)
                continue;

            mat4 world = scene.GetWorldMatrix(state.nodeId);
            vec3 pos = vec3(world[3]);
            ma_sound_set_position(state.sound, pos.x, pos.y, pos.z);
        }
    }
} // namespace pe

#endif // PE_AUDIO
