// Module 1: PE RHI Abstraction, Pimpl/Handle Erasure & C++ Plumbing
window.PE_MODULES.push({
  id: 'm1-rhi-cpp',
  title: 'RHI Abstraction & C++ Plumbing',
  shortTitle: 'RHI & C++ Plumbing',
  summary: 'How PhasmaEngine isolates Vulkan, DX12, and WebGPU behind opaque Impl bridges, mirrored hot fields, DLL-stable FNV-1a type IDs, alignment bitmath, DeletionQueue, and thread-safe deferred destruction.',
  focusTags: ['C++', 'Pimpl/Impl', 'DeletionQueue', 'Alignment', 'ThreadPool'],
  questions: [
    {
      id: 'm1-q1',
      type: 'mcq',
      difficulty: 'core',
      tags: ['C++', 'Vulkan', 'DX12', 'WebGPU'],
      prompt: 'How does PhasmaEngine keep public headers like `Buffer.h`, `Image.h`, and `Command.h` free of `<vulkan/vulkan.hpp>`, `<d3d12.h>`, and `<webgpu/webgpu.h>` while avoiding virtual calls on hot getters like `Buffer::Size()` or `Image::GetWidth()`?',
      options: [
        'Every public class inherits from a pure-virtual `IRhiObject` and calls virtual getters on each backend subclass.',
        'Public classes own an opaque forward-declared `struct Impl *m_impl` (defined in `*_Internal.h`) for backend calls, and mirror cheap metadata (`m_size`, `m_data`, `m_width`, `m_format`) directly on the outer object.',
        'All backends are selected at compile time via `#ifdef` inside `Buffer.h` so only one backend can exist per binary.',
        'Handles are stored as `std::variant<VkBuffer, ID3D12Resource*, WGPUBuffer>` inside every public header.'
      ],
      answer: 1,
      explanation: 'PE uses a classic Pimpl / opaque `struct Impl` boundary (`Buffer_Internal.h`, `Image_Internal.h`, `CommandBuffer_Internal.h`) dispatched at runtime via `RHII.GetApi()`. Because chasing `m_impl->...` on every getter hurts cache locality and forces extra indirection, PE explicitly mirrors hot read-only/mapped fields (`m_size`, `m_data`, `m_width`, `m_height`, `m_format`) on the outer wrapper class.',
      pseudocode: `class Buffer {
  struct Impl;            // opaque in public header
  Impl* m_impl;           // runtime backend (Vulkan / DX12 / WebGPU)
  size_t m_size;          // mirrored: zero-cost inline getter
  void*  m_data;          // mirrored mapped ptr
};`,
      realCode: `// Phasma/Core/Code/API/Buffer.h:80-83
Impl *m_impl;
size_t m_size; // mirrored to avoid Impl hop on hot getters
void *m_data;  // mirrored mapped pointer (nullptr when unmapped)
PeBufferUsageFlags m_usage;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Buffer.h', symbol: 'Buffer', line: 38 },
        { file: 'Phasma/Core/Code/API/Image.h', symbol: 'Image', line: 63 },
        { file: 'Phasma/Core/Code/API/RHI_Internal.h', symbol: 'RHI::Impl', line: 7 }
      ],
      aiTrap: 'AI code often either includes `<vulkan/vulkan.h>`/`<d3d12.h>` directly in neutral headers (breaking cross-platform builds and exploding compile times) OR makes every tiny getter `virtual`, adding unnecessary vtable hops in tight draw loops.'
    },
    {
      id: 'm1-q2',
      type: 'code-audit',
      difficulty: 'deep',
      tags: ['C++', 'AI-Trap'],
      prompt: 'An AI assistant wrote a helper that destroys and immediately recreates a render-target `Image` during a live frame resize without waiting for the GPU. Click the buggy line(s) and identify the real C++/GPU lifetime hazard.',
      codeLines: [
        'void ResizeTarget(Image *&target, uint32_t w, uint32_t h) {',
        '    RHII.SetDeferDestroy(false);',
        '    Image::Destroy(target);',
        '    target = Image::Create({ .width = w, .height = h, .format = PE_FORMAT_R16G16B16A16_SFLOAT });',
        '    m_passDescriptor->SetImageView(0, target->GetSRV());',
        '}'
      ],
      bugLines: [2],
      options: [
        'Line 2 disables deferred destruction (`SetDeferDestroy(false)`), so `Image::Destroy` frees the GPU image and C++ object immediately while an in-flight command buffer may still sample it AND the new `Image::Create` can reuse the exact same pointer address (ABA cache/descriptor bug).',
        'Line 4 uses designated initializers, which are illegal in C++20.',
        'Line 3 takes `target` by reference, which causes a double-delete.',
        'Line 5 should call `GetRTV()` instead of `GetSRV()`.'
      ],
      answer: 0,
      explanation: 'Look at `RHI::SetDeferDestroy(bool)` in `RHI.h`: while `t_deferDestroy` is true (and deletion queues exist), `Image::Destroy` and `Buffer::Destroy` push destruction into `m_deletionQueues[m_frameCounter % N]`. That solves TWO bugs at once: (1) GPU use-after-free while previous frames are still executing, and (2) C++ pointer-address reuse (ABA) where a freshly allocated `Image*` gets the exact same heap address as the old one, tricking descriptor/framebuffer caches into thinking nothing changed!',
      pseudocode: `// Safe mid-frame recreation:
RHII.SetDeferDestroy(true);        // thread_local guard
Image::Destroy(oldImg);            // queued to m_deletionQueues[m_frameCounter % N]
newImg = Image::Create(...);       // guaranteed distinct address from oldImg!
// ... oldImg is destroyed only after frame N finishes GPU execution`,
      realCode: `// Phasma/Core/Code/API/RHI.h:263-266
// While on, Image::Destroy and Buffer::Destroy on the calling thread hand the object to the deletion queue,
// so nothing created meanwhile reuses its address while a descriptor or cache may still name it.
void SetDeferDestroy(bool defer);
bool DefersDestroy() const;`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'RHI::SetDeferDestroy', line: 265 },
        { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'RHI::DefersDestroy', line: 2994 }
      ],
      liveLab: 'cpp-timeline-deletion',
      aiTrap: 'AI frequently deletes and immediately recreates a `Buffer*` or `Image*` on the CPU, then compares `if (cachedPtr == currentPtr) return;` — when `new` reuses the freed heap block, the cache falsely skips rebinding and hands a destroyed resource to DX12!'
    },
    {
      id: 'm1-q3',
      type: 'mcq',
      difficulty: 'core',
      tags: ['C++'],
      prompt: 'Why does `RHI::Align(size_t size, size_t alignment)` compute `(size + (alignment - 1)) & ~(alignment - 1)` — and what hidden precondition MUST `alignment` satisfy for this bitmath to be correct?',
      options: [
        'It works for any positive integer `alignment`, including non-powers-of-two like 24 or 48.',
        '`alignment` MUST be a power of two (e.g., 16, 64, 256); otherwise `alignment - 1` is not a solid low-bit mask and the result is silently wrong.',
        'It rounds `size` DOWN to the nearest multiple of `alignment`.',
        'It only works when `size` is already a multiple of 4.'
      ],
      answer: 1,
      explanation: 'The classic bit-twiddling round-up `(size + (A - 1)) & ~(A - 1)` relies on `A` being a power of two so `A - 1` has all 1s in the low `log2(A)` bits and 0s above. Hardware GPU alignments (Vulkan `minUniformBufferOffsetAlignment` / `minStorageBufferOffsetAlignment`; on DX12 PE uses `D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT` = 256, `D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT` = 16 and `D3D12_TEXTURE_DATA_PITCH_ALIGNMENT` = 256) are always powers of two. For arbitrary non-power-of-two strides you must use `((size + A - 1) / A) * A`.',
      pseudocode: `// Power-of-two alignment (A = 256 -> A-1 = 0xFF, ~(A-1) = ~0xFF):
Align(300, 256) = (300 + 255) & ~255 = 555 & ~255 = 512

// Non-power-of-two TRAP (A = 48 -> 47 = 0b101111):
// Bitmask breaks! Use ((size + A - 1) / A) * A instead.`,
      realCode: `// Phasma/Core/Code/API/RHI.h:235-239
size_t Align(size_t size, size_t alignment) { return alignment > 1 ? (size + (alignment - 1)) & ~(alignment - 1) : size; }
size_t AlignUniform(size_t size) { return Align(size, m_minUniformBufferOffsetAlignment); }
size_t AlignStorage(size_t size) { return Align(size, m_minStorageBufferOffsetAlignment); }
size_t AlignStorageAs(size_t size, size_t alignment) { return AlignStorage(Align(size, alignment)); }
size_t AlignTextureRowPitch(size_t rowBytes) { return Align(rowBytes, m_textureDataPitchAlignment); }`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'RHI::Align', line: 235 }
      ],
      liveLab: 'cpp-memory-rebar',
      aiTrap: 'AI often hardcodes `256` or forgets `AlignTextureRowPitch` when uploading images to DX12 (`D3D12_TEXTURE_DATA_PITCH_ALIGNMENT = 256`), causing skewed/striped textures on DX12 while Vulkan accepts tightly packed rows.'
    },
    {
      id: 'm1-q4',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['C++'],
      prompt: 'Why does PhasmaEngine compute `pe::ID::GetTypeID<T>()` using a `constexpr` 64-bit FNV-1a hash of `__FUNCSIG__` / `__PRETTY_FUNCTION__` (with `struct `/`class `/`enum ` stripped on MSVC) instead of `typeid(T).hash_code()` or a static counter `static size_t id = NextID()`?',
      options: [
        'Because `typeid(T)` cannot be used in C++20.',
        'Because `static size_t` counters inside header templates get duplicated across DLL boundaries (Editor EXE vs EditorModule / native game DLL), giving the same C++ type two different IDs unless hashed deterministically from its canonical name.',
        'Because FNV-1a is cryptographically secure against memory corruption.',
        'Because `GetTypeID<T>()` needs to return different IDs for `Foo` and `Foo*`.'
      ],
      answer: 1,
      explanation: 'In multi-DLL engines (PhasmaCore, PhasmaEditorModule, hot-reloaded native game modules), a header-inline `static size_t id = NextID()` produces a DIFFERENT static variable per DLL! Hashing the compiler-intrinsic type name at compile time (`constexpr`) produces identical zero-cost 64-bit IDs across every DLL and even across compilers (stripping MSVC’s `class `/`struct ` prefix). Notice `remove_all_pointers_and_references_t<T>` ensures `GetTypeID<int*>() == GetTypeID<int>()`.',
      pseudocode: `// Header template static counter FAILS across DLLs:
//   Editor.exe gets ID 4 for DepthPass
//   Game.dll   gets ID 1 for DepthPass  -> map lookup misses!
// constexpr FNV-1a(type_name<CleanType>()):
//   Both DLLs compute the exact same 64-bit compile-time constant!`,
      realCode: `// Phasma/Core/Code/Base/Base.h:106-121
template <class T>
constexpr size_t GetTypeID() noexcept {
    using CleanType = remove_all_pointers_and_references_t<T>;
    return static_cast<size_t>(detail::fnv1a_64(detail::type_name<CleanType>()));
}
// ...
static_assert(GetTypeID<int>() != GetTypeID<float>(), "TypeID: int/float collision");
static_assert(GetTypeID<int *>() == GetTypeID<int>(), "TypeID: pointer strip broken");`,
      refs: [
        { file: 'Phasma/Core/Code/Base/Base.h', symbol: 'pe::ID::GetTypeID', line: 107 }
      ],
      aiTrap: 'AI loves writing `template<class T> size_t TypeId() { static size_t id = counter++; return id; }` for ECS/component registries — it works in single-binary toy tests and silently breaks the moment you split into DLLs.'
    },
    {
      id: 'm1-q5',
      type: 'mcq',
      difficulty: 'core',
      tags: ['C++'],
      prompt: 'Look at `RHI`’s class declaration: `class RHI : public NoCopy, public NoMove`, while `Buffer : public NoCopy`. Why do GPU resource wrappers delete copy construction/assignment (`NoCopy`)?',
      options: [
        'Because copying a `std::string m_name` is too slow.',
        'Because GPU wrappers own raw backend handles (`Impl*`, `VmaAllocation`, `VkBuffer`, `ID3D12Resource*`) — a shallow default copy would create two owners and trigger a double-free / double-destroy when destructors run.',
        'Because C++ forbids copying classes with `private` constructors.',
        'Because Vulkan handles are `const` pointers.'
      ],
      answer: 1,
      explanation: 'Any C++ object managing a unique OS/GPU handle (`Impl*`, `VmaAllocation`, `VkSemaphore`, `ComPtr`) must obey the Rule of Zero/Five. Inheriting `NoCopy` deletes the copy constructor and copy-assignment operator at compile time, preventing accidental pass-by-value or `std::vector` copy double-frees. Singletons like `RHI` also inherit `NoMove` because moving the global device out from under pointers would dangle everything.',
      pseudocode: `struct NoCopy {
  NoCopy(const NoCopy&) = delete;
  NoCopy& operator=(const NoCopy&) = delete;
};
// Attempting: Buffer copy = *buf; -> compile error instead of double vmaDestroyBuffer!`,
      realCode: `// Phasma/Core/Code/Base/Base.h:149-157
class NoCopy {
public:
    NoCopy() = default;
    NoCopy(const NoCopy &) = delete;
    NoCopy &operator=(const NoCopy &) = delete;
    NoCopy(NoCopy &&) = default;
    NoCopy &operator=(NoCopy &&) = default;
};`,
      refs: [
        { file: 'Phasma/Core/Code/Base/Base.h', symbol: 'NoCopy / NoMove', line: 149 },
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'class RHI', line: 146 }
      ],
      aiTrap: 'AI-generated C++ wrappers frequently define a destructor (`~MyBuffer() { vkDestroyBuffer(...); }`) without deleting copy/move operations — the moment you `push_back(MyBuffer(...))` into a `std::vector`, the temporary’s destructor destroys the live GPU handle!'
    },
    {
      id: 'm1-q6',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['C++', 'Vulkan', 'DX12'],
      prompt: 'Why does `Buffer` carry `const uint64_t m_uniqueId = NextDescriptorResourceId();` instead of relying purely on `Buffer*` pointer equality when descriptors check whether a resource changed?',
      options: [
        'Pointers cannot be hashed in `std::unordered_map`.',
        'A monotonically increasing 64-bit ID defeats pointer-reuse (ABA) bugs: if buffer A is destroyed and buffer B is allocated at the exact same heap address, `m_uniqueId` is still guaranteed different.',
        'Because Vulkan requires a 64-bit `uniqueId` in `VkBufferCreateInfo`.',
        'To serialize buffers to JSON scenes.'
      ],
      answer: 1,
      explanation: 'Pointer equality fails the ABA test: `Destroy(bufA)` followed by `Create(bufB)` can return the exact same memory address from the C++ allocator! A 64-bit monotonic counter (`NextDescriptorResourceId()`) never wraps in practice, so descriptor caches can detect buffer replacement reliably even when heap addresses repeat.',
      pseudocode: `// Pointer ABA hazard:
//   bufA = 0x00001234 -> Destroy(bufA) -> bufB = Create() -> returns 0x00001234!
//   if (boundPtr == bufB) skip_rebind(); // BUG: skips rebind, GPU reads freed handle!
// With uniqueId:
//   bufA.uniqueId = 41, bufB.uniqueId = 42 -> ALWAYS detects replacement!`,
      realCode: `// Phasma/Core/Code/API/Buffer.h:58, 86
uint64_t GetUniqueId() const { return m_uniqueId; }
// ...
const uint64_t m_uniqueId = NextDescriptorResourceId();`,
      refs: [
        { file: 'Phasma/Core/Code/API/Buffer.h', symbol: 'Buffer::GetUniqueId', line: 58 }
      ],
      liveLab: 'cpp-descriptor-rebind',
      aiTrap: 'AI caches bound resources by raw `void*` or `Buffer*` pointers all the time, missing ABA pointer reuse whenever buffers grow/reallocate.'
    },
    {
      id: 'm1-q7',
      type: 'code-audit',
      difficulty: 'deep',
      tags: ['C++', 'Sync', 'AI-Trap'],
      prompt: 'An AI assistant rewrote `RHI::DefersDestroy()` / `AddToDeletionQueue()` as below (this is not the engine code). Click the line that would cause infinite recursion during engine shutdown if `m_deletionQueues` is empty!',
      codeLines: [
        'void RHI::AddToDeletionQueue(std::function<void()> &&deletor) {',
        '    if (m_deletionQueues.empty()) {',
        '        deletor();',
        '        return;',
        '    }',
        '    m_deletionQueues[m_frameCounter % m_deletionQueues.size()]->Push(std::move(deletor));',
        '}',
        'bool RHI::DefersDestroy() const {',
        '    return t_deferDestroy; // <-- audit this line!',
        '}'
      ],
      bugLines: [9],
      options: [
        'Line 9 omits `&& !m_deletionQueues.empty()`: during shutdown (after queues are cleared), `Buffer::Destroy` sees `DefersDestroy() == true`, calls `AddToDeletionQueue([&]{ Buffer::Destroy(...); })`, which executes immediately because `m_deletionQueues.empty()`, calling `Buffer::Destroy` again forever (stack overflow)!',
        'Line 6 uses modulo `%`, which divides by zero even when guarded by line 2.',
        'Line 3 should use `std::move(deletor)()` or it will not compile.',
        'Line 9 must acquire a global mutex before reading `t_deferDestroy`.'
      ],
      answer: 0,
      explanation: 'PE’s own comment in `RHI.cpp:2993` nails this exact edge case: `// Without queues AddToDeletionQueue runs the deletor at once, which would defer again.` Checking `return t_deferDestroy && !m_deletionQueues.empty();` breaks the cycle cleanly during teardown.',
      pseudocode: `DefersDestroy():
  return t_deferDestroy && !m_deletionQueues.empty()
// If m_deletionQueues is empty (shutdown), Destroy() takes the direct delete path immediately.`,
      realCode: `// Phasma/Core/Code/API/RHI.cpp:2993-2997
// Without queues AddToDeletionQueue runs the deletor at once, which would defer again.
bool RHI::DefersDestroy() const
{
    return t_deferDestroy && !m_deletionQueues.empty();
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'RHI::DefersDestroy', line: 2994 }
      ],
      aiTrap: 'Deferred-deletion loops written by AI routinely stack-overflow during shutdown because they forget that teardown clears the queue array while `deferDestroy` may still be toggled on.'
    },
    {
      id: 'm1-q8',
      type: 'mcq',
      difficulty: 'core',
      tags: ['C++'],
      prompt: 'In `Base.h`, `detail::ToUintPtr(T v)` uses `if constexpr` plus a C++20 `requires { typename T::CType; }` branch. Why is that needed for Vulkan-Hpp (`vulkan.hpp`) handles?',
      options: [
        'Because `VkQueue` is always a 32-bit integer on Windows.',
        'Because in `vulkan.hpp`, C++ wrapper handles like `vk::Queue` and `vk::CommandBuffer` are struct wrappers (not raw pointers/integers) that expose `using CType = VkQueue;` — converting via `static_cast<CType>(v)` and recursing lands in the pointer branch (or the integral branch where a non-dispatchable handle is a `uint64_t`), so every handle kind ends up as `uintptr_t`.',
        'Because `reinterpret_cast<uintptr_t>` works on any C++ struct.',
        'Because DX12 `ComPtr` exposes `CType`.'
      ],
      answer: 1,
      explanation: 'Vulkan has two handle kinds: dispatchable handles (pointers like `VkCommandBuffer`, `VkQueue`) and non-dispatchable handles (`uint64_t` on 32-bit platforms, pointers on 64-bit, like `VkSemaphore`, `VkImage`). `vulkan.hpp` wraps both in strong structs exposing `CType`. PE’s `ToUintPtr` unwraps `CType` via a C++20 `requires` clause and stores a uniform `PeBackendHandle` (`uintptr_t`) on `PeHandle`.',
      pseudocode: `ToUintPtr(v):
  if integral -> static_cast<uintptr_t>(v)
  if pointer  -> reinterpret_cast<uintptr_t>(v)
  if has CType -> ToUintPtr(static_cast<T::CType>(v)) // unwraps vk::Queue -> VkQueue -> uintptr_t`,
      realCode: `// Phasma/Core/Code/Base/Base.h:8-28
template <typename T>
constexpr uintptr_t ToUintPtr(T v) noexcept
{
    if constexpr (std::is_integral_v<T>)
    {
        return static_cast<uintptr_t>(v);
    }
    else if constexpr (std::is_pointer_v<T>)
    {
        return reinterpret_cast<uintptr_t>(v);
    }
    else if constexpr (requires { typename T::CType; })
    {
        using CType = typename T::CType;
        return ToUintPtr(static_cast<CType>(v)); // explicit cast works in all modes
    }
    else
    {
        static_assert(!sizeof(T), "ToUintPtr: unsupported handle type");
    }
}`,
      refs: [
        { file: 'Phasma/Core/Code/Base/Base.h', symbol: 'pe::detail::ToUintPtr', line: 9 }
      ],
      aiTrap: 'AI often tries `reinterpret_cast<uint64_t>(vkCmd)` directly on `vk::CommandBuffer`, which fails to compile: `vk::CommandBuffer` is a class, not a pointer or an integer.'
    },
    {
      id: 'm1-q9',
      type: 'mcq',
      difficulty: 'core',
      tags: ['C++'],
      prompt: 'In `RHI.h`, why are `m_swapchainImageCount` and `m_frameCounter` declared as `std::atomic<uint32_t>` instead of plain `uint32_t`?',
      options: [
        'Because GPUs read `m_frameCounter` directly from CPU memory.',
        'Because worker threads (building `PassInfo`s or calling `AddToDeletionQueue` from asset loader threads) read them concurrently while the main thread increments frames or recreates the swapchain during `ChangePresentMode`.',
        'Because `std::atomic` automatically acquires a mutex around every swapchain call.',
        'Because C++20 requires all class counters to be atomic.'
      ],
      answer: 1,
      explanation: 'In C++, a concurrent unsynchronized read and write on a plain `uint32_t` is Undefined Behavior (data race). Loader/worker threads read `m_frameCounter` when calling `AddToDeletionQueue` and read `m_swapchainImageCount` when sizing `PassInfo::m_descriptorsPF` — making them `std::atomic<uint32_t>` prevents data races and ensures workers never observe `0` mid-swapchain-recreation.',
      pseudocode: `// Main thread:  m_frameCounter++;  // atomic
// Loader thread: m_deletionQueues[m_frameCounter % N]->Push(deletor); // race-free read!`,
      realCode: `// Phasma/Core/Code/API/RHI.h:295-297
// Read by workers that build PassInfos while ChangePresentMode recreates the swapchain: it never reads 0 mid-way.
std::atomic<uint32_t> m_swapchainImageCount{0};
std::atomic<uint32_t> m_frameCounter{0}; // read by AddToDeletionQueue from loader threads`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'm_swapchainImageCount / m_frameCounter', line: 296 }
      ],
      aiTrap: 'AI assumes "reading an `int` on x86 is fine" — in C++ it is UB (compilers can hoist/tear reads), and during swapchain recreation a non-atomic clear+resize briefly exposes `size() == 0`, causing division-by-zero in `% swapchainImageCount`!'
    },
    {
      id: 'm1-q10',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['C++'],
      prompt: 'In `Command.h`, `GetUboDataOffset(T offset)` returns `static_cast<uint32_t>(offset >> 6)`. What does `>> 6` represent physically in the shader’s UBO buffer?',
      options: [
        'Dividing a byte offset by 64 (`sizeof(float4x4)` / 16 floats), because the shader indexes the UBO as an array of `float4x4` chunks (`mat4 data[...]`).',
        'Multiplying the offset by 64 bytes for cache-line padding.',
        'Dividing by 6 bytes per vertex.',
        'Extracting the top 6 bits of a GPU virtual address.'
      ],
      answer: 0,
      explanation: '`2^6 = 64` bytes, which is the exact size of a 4×4 float matrix (`float4x4` = 16 × 4 bytes). Shifting right by 6 converts a byte offset into a `float4x4` element index (`offset / 64`). Notice `static_assert(std::is_integral_v<T>)` guards against accidentally passing a float.',
      pseudocode: `// Byte offset 256 -> 256 >> 6 = 4 (fourth float4x4 slot in UBO array)`,
      realCode: `// Phasma/Core/Code/API/Command.h:27-35
template <class T>
inline uint32_t GetUboDataOffset(T offset) {
    static_assert(std::is_integral_v<T>, "T must be integral");
    // THe UBO data buffer is using mat4 chunks, so we need to align the offset as such
    // tbuffer UBO { float4x4 data[MAX_DATA_SIZE]; };
    return static_cast<uint32_t>(offset >> 6);
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.h', symbol: 'GetUboDataOffset', line: 28 }
      ],
      aiTrap: 'AI frequently passes raw byte offsets into a `StructuredBuffer<float4x4>` or element indices into a `ByteAddressBuffer::Load4(byteOffset)`, causing off-by-64× garbage transforms.'
    },
    {
      id: 'm1-q11',
      type: 'mcq',
      difficulty: 'core',
      tags: ['C++'],
      prompt: 'Look at `OrderedMap<Key, Value>` in `Base.h`, which stores values in a `std::list<Value>` and maps keys to `std::list<Value>::iterator` inside an `std::unordered_map`. Why use `std::list` instead of `std::vector` for the value storage?',
      options: [
        '`std::list` is faster to iterate than `std::vector` due to CPU prefetching.',
        '`std::list` guarantees iterator/reference stability on insertion and erasure of other elements, so the iterators stored inside `m_map` never dangle when `m_list` grows (unlike `std::vector` reallocation).',
        '`std::vector` cannot store pointers like `IRenderPassComponent*`.',
        '`std::list` uses less memory per element than `std::vector`.'
      ],
      answer: 1,
      explanation: 'A `std::vector` reallocates its backing array on growth, invalidating every iterator/pointer into it. `std::list` nodes never move in memory, so the iterator `std::prev(m_list.end())` that `try_emplace` stores with `m_map.emplace(key, iter)` stays valid across any number of insertions and erasures while preserving deterministic insertion order for pass iteration.',
      pseudocode: `OrderedMap:
  m_list: [Val0] <-> [Val1] <-> [Val2]   (stable addresses, deterministic order)
  m_map:  Key0 -> iter(Val0), Key1 -> iter(Val1)  (O(1) lookup, never invalidated!)`,
      realCode: `// Phasma/Core/Code/Base/Base.h:239-249
template <class... Args>
std::pair<bool, iterator> try_emplace(const Key &key, Args &&...args) {
    auto it = m_map.find(key);
    if (it != m_map.end()) return {false, it->second};
    m_list.emplace_back(std::forward<Args>(args)...);
    auto iter = std::prev(m_list.end());
    m_map.emplace(key, iter);
    return {true, iter};
}`,
      refs: [
        { file: 'Phasma/Core/Code/Base/Base.h', symbol: 'OrderedMap', line: 171 }
      ],
      aiTrap: 'AI often builds an "ordered map" by storing `std::vector<Value>::iterator` or `Value*` inside a `std::unordered_map` — the very first vector reallocation turns every map entry into a dangling pointer.'
    },
    {
      id: 'm1-q12',
      type: 'multi-select',
      difficulty: 'deep',
      tags: ['C++', 'Sync'],
      prompt: 'In PhasmaEngine’s parallel skinned joint-palette upload (`Scene::UpdateUniformData` using `ThreadPool::ParallelFor`), which of the following invariants are REQUIRED so workers can write into the mapped storage buffer safely without locks?',
      options: [
        'The recycled frame’s GPU completion fence/semaphore must be waited on BEFORE CPU workers start writing that frame’s mapped buffer.',
        'Each worker writes only to its own disjoint node and byte range inside the mapped buffer.',
        'All `ParallelFor` jobs must join before the command buffer is submitted to the GPU queue.',
        'Every worker must call `vkQueueSubmit` individually after writing its slice.'
      ],
      answers: [0, 1, 2],
      explanation: 'Lock-free parallel buffer writes work cleanly when (1) the GPU is done reading that frame slot (previous frame fence waited), (2) each `SkinJob` owns a non-overlapping byte span in the mapped buffer (zero write-write races), and (3) all workers join before `Queue::Submit` so the GPU observes complete data. Workers never submit individually—and `ParallelFor(skins.size(), 64, 8, prepare)` only adds pool workers at >=128 jobs (at least 64 jobs per worker, at most 8 threads including the caller), so small scenes stay serial with zero wake overhead.',
      pseudocode: `// 1. Wait previous frame GPU fence (buffer slot is idle)
// 2. ParallelFor(jobs, 64, 8): extra workers only when jobs >= 128 (>= 64 jobs each) -> each job writes disjoint [byteOffset, byteOffset+len)
// 3. Join all workers (implicit barrier at end of ParallelFor)
// 4. Record & Submit command buffer`,
      realCode: `// docs/wiki/architecture/rendering.md:59
// At least 128 jobs run through \`ThreadPool::ParallelFor\` (the caller plus up to seven Update-pool workers,
// 64 jobs each at least); smaller batches stay serial. Workers capture a span of the caller's jobs and
// touch only their own node and byte range. The recycled frame's fence precedes these writes, and all
// jobs join before submission or error propagation.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Joint Palette Uploads', line: 55 }
      ],
      aiTrap: 'AI loves spawning async tasks for uniform uploads and forgetting to join before `Queue::Submit`, OR forgetting that writing into a single shared buffer without per-frame-in-flight buffering races against the GPU rendering frame N-1.'
    },
    {
      id: 'm1-q13',
      type: 'api-match',
      difficulty: 'core',
      tags: ['C++', 'Vulkan', 'DX12', 'WebGPU'],
      prompt: 'Match each PhasmaEngine neutral RHI concept on the left to how its C++ abstraction actually maps in the engine.',
      leftLabel: 'PhasmaEngine Neutral Type',
      rightLabel: 'Implementation Role',
      pairs: [
        { left: 'RHI::Impl (RHI_Internal.h)', right: 'Virtual backend interface implemented by VulkanRhiImpl / Dx12RhiImpl / WebGpuRhiImpl' },
        { left: 'DeletionQueue', right: 'Mutex-guarded deque of std::function<void()> flushed per frame slot after GPU wait' },
        { left: 'PushConstantsBlock<128>', right: '128 B byte array (size checked as a multiple of 4 at compile time) with an overflow check in Set()' },
        { left: 'Buffer::m_uniqueId', right: 'Monotonic 64-bit resource ID preventing descriptor cache ABA pointer reuse' }
      ],
      explanation: 'Together these four primitives form the backbone of PE’s neutral RHI layer: polymorphic backend isolation (`Impl`), safe asynchronous GPU lifetime cleanup (`DeletionQueue`), bounds-checked 128-byte push constants (`PushConstantsBlock`), and ABA-proof resource identity (`m_uniqueId`).',
      pseudocode: `Public API (Buffer / CommandBuffer / RHI)
  ├── Hot metadata mirrored inline (size, format, data ptr)
  ├── Backend work -> m_impl->Method(...)
  └── Lifetime -> DeletionQueue[frameIndex] + monotonic uniqueId`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'DeletionQueue', line: 133 },
        { file: 'Phasma/Core/Code/API/Command.h', symbol: 'PushConstantsBlock', line: 70 }
      ],
      aiTrap: 'AI tends to over-abstract with 4 layers of factory interfaces while forgetting the mundane things that actually crash renderers: deletion queues, alignment, and pointer-reuse identity.'
    },
    {
      id: 'm1-q14',
      type: 'mcq',
      difficulty: 'core',
      tags: ['C++', 'DX12'],
      prompt: 'Why does `Command.h` contain `#undef MemoryBarrier` right after its `#include` directives?',
      options: [
        'Because Vulkan defines a macro named `MemoryBarrier`.',
        'Because Windows SDK headers (`<winnt.h>` / `<windows.h>`) define a preprocessor macro `#define MemoryBarrier __faststorefence` (x64), which silently renames `CommandBuffer::MemoryBarrier(...)` wherever the macro is visible, so declarations, definitions and calls stop matching!',
        'Because C++20 removed `std::atomic_thread_fence`.',
        'To disable CPU memory barriers on x86.'
      ],
      answer: 1,
      explanation: 'Classic Windows/C++ graphics header hazard! `<windows.h>` pollutes the global preprocessor namespace with macros like `MemoryBarrier`, `min`, `max`, `near`, `far`, `CreateSemaphore`, and `DrawText`. Without `#undef MemoryBarrier`, `void MemoryBarrier(const MemoryBarrierInfo &info);` becomes `void __faststorefence(...)` in every file that saw the macro but not in files that did not, which surfaces as cryptic compile or link errors.',
      pseudocode: `// Without #undef MemoryBarrier on Windows:
//   cmd->MemoryBarrier(info);
//   expands to -> cmd->__faststorefence(info);  // cryptic compile failure!`,
      realCode: `// Phasma/Core/Code/API/Command.h:3-5
#include "API/RHITypes.h"

#undef MemoryBarrier`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.h', symbol: '#undef MemoryBarrier', line: 5 }
      ],
      aiTrap: 'AI adds `#include <windows.h>` in a header without `NOMINMAX` (and without `#undef MemoryBarrier`) and breaks `std::min` / `std::max` or `CommandBuffer::MemoryBarrier` downstream.'
    },
    {
      id: 'm1-q15',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['C++'],
      prompt: 'Look at `VulkanCommandBufferImpl::BeginPass` in `VulkanCommandBufferImpl.cpp`: it declares `thread_local std::vector<ImageBarrierInfo> attachmentBarriers;` followed by `.clear(); .reserve(count);`. Why `thread_local` instead of a local `std::vector` or a `static` vector?',
      options: [
        'Because `std::vector` cannot be constructed on the stack inside a member function.',
        '`thread_local` reuses the vector’s heap capacity across every pass and frame (zero per-pass `malloc`/`free`) while remaining 100% race-free if multiple threads record command buffers simultaneously (unlike a shared `static`).',
        'Because Vulkan requires barrier arrays to live in thread-local storage.',
        'Because `thread_local` automatically frees memory at the end of every function call.'
      ],
      answer: 1,
      explanation: 'A plain local `std::vector` allocates and frees heap memory on every `BeginPass` call (dozens of times per frame). A shared `static` vector would cause a data race across multi-threaded command recording. `thread_local` gives each recording thread its own persistent scratch buffer: after the first frame warms its capacity, `.clear()` keeps the capacity and costs zero allocations.',
      pseudocode: `// Per-pass hot path:
thread_local vector<Barrier> scratch;
scratch.clear();       // keeps heap capacity! 0 allocs after warmup, thread-safe!
scratch.reserve(count);`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp:223-226
// Thread-local scratch avoids per-pass heap allocations.
thread_local std::vector<ImageBarrierInfo> attachmentBarriers;
attachmentBarriers.clear();
attachmentBarriers.reserve(count);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'VulkanCommandBufferImpl::BeginPass', line: 209 }
      ],
      aiTrap: 'AI either allocates fresh `std::vector`s inside every draw/pass call (choking the allocator) or makes them plain `static` (introducing silent thread-safety crashes the moment parallel command recording is enabled).'
    }
  ]
});
