#include "BuildGameDialog.h"
#include "Base/Process.h"
#include "ECS/Context.h"
#include "GUI/GUI.h"
#include "GUI/GUIState.h"
#include "GUI/Helpers.h"
#include "GUI/Widgets/FileSelector.h"
#include "Scene/Scene.h"
#include "Systems/RendererSystem.h"
#include "imgui/imgui.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>

#if !defined(PE_WEB)
#if defined(PE_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#endif

namespace pe
{
    namespace
    {
        constexpr size_t kMaxOverwriteScanEntries = 50000;
        constexpr size_t kMaxBuildLogBytes = 256 * 1024;
        constexpr const char *kBuildMarkerFileName = ".phasma_build";
        constexpr const char *kDestinationRefused =
            "Destination folder is not empty and was not created by Build Game. Choose a new or empty folder.";

        Scene *CurrentScene()
        {
            auto *renderer = GetGlobalSystem<RendererSystem>();
            return renderer ? &renderer->GetScene() : nullptr;
        }

        const char *TargetId(int target)
        {
            return target == 1 ? "web" : "desktop";
        }

        std::filesystem::path NormalizeDirectoryPath(const std::filesystem::path &path)
        {
            std::filesystem::path normalized = path.lexically_normal();
            while (normalized.filename().empty() &&
                   normalized.has_parent_path() &&
                   normalized != normalized.root_path())
            {
                normalized = normalized.parent_path();
            }

            return normalized;
        }

        std::filesystem::path NormalizeAbsolute(const std::filesystem::path &path)
        {
            std::error_code ec;
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
            if (!ec)
                return NormalizeDirectoryPath(canonical);

            ec.clear();
            const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
            return NormalizeDirectoryPath(ec ? path : absolute);
        }

        bool IsWithin(const std::filesystem::path &child, const std::filesystem::path &parent)
        {
            const std::filesystem::path normChild = NormalizeAbsolute(child);
            const std::filesystem::path normParent = NormalizeAbsolute(parent);
            const std::filesystem::path relative = normChild.lexically_relative(normParent);
            if (relative.empty())
                return normChild == normParent;

            return !relative.is_absolute() && *relative.begin() != "..";
        }

#if !defined(PE_WEB)
        std::string PythonBinaryName()
        {
#if defined(PE_WIN32)
            return "python";
#else
            return "python3";
#endif
        }
        std::string ExporterBinaryName()
        {
#if defined(PE_WIN32)
            return "PhasmaExport.exe";
#else
            return "PhasmaExport";
#endif
        }

        std::string PlayerBinaryName()
        {
#if defined(PE_WIN32)
            return "PhasmaPlayer.exe";
#else
            return "PhasmaPlayer";
#endif
        }

        std::filesystem::path FindCoreLibraryInDir(const std::filesystem::path &dir)
        {
#if defined(PE_WIN32)
            const std::filesystem::path dll = dir / "PhasmaCore.dll";
            std::error_code ec;
            if (std::filesystem::is_regular_file(dll, ec))
                return dll;

            return {};
#else
            std::error_code ec;
            for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
            {
                if (!entry.is_regular_file(ec) && !entry.is_symlink(ec))
                    continue;

                const std::string name = PathUtf8(entry.path().filename());
                if (name.starts_with("libPhasmaCore.so"))
                    return entry.path();
            }

            return {};
#endif
        }

        std::filesystem::path FindWebExportScript(const std::filesystem::path &startDir)
        {
            std::filesystem::path current = NormalizeDirectoryPath(startDir);
            std::error_code ec;
            for (int depth = 0; depth < 6 && !current.empty(); ++depth)
            {
                const std::filesystem::path candidate = current / "tools" / "export_web.py";
                if (std::filesystem::is_regular_file(candidate, ec))
                    return candidate;

                const std::filesystem::path parent = current.parent_path();
                if (parent == current)
                    break;

                current = parent;
            }

            return {};
        }

        // The same lookup as tools/export_web.py: EMSDK, or ~/emsdk when it is unset. The toolchain file is what the
        // wasm-player preset loads, so its presence tells a real emsdk from a folder with that name.
        bool HasEmsdkToolchain()
        {
#if defined(PE_WIN32)
            const char *home = std::getenv("USERPROFILE");
#else
            const char *home = std::getenv("HOME");
#endif
            const char *emsdk = std::getenv("EMSDK");

            std::filesystem::path root;
            if (emsdk)
                root = emsdk;
            else if (home)
                root = std::filesystem::path(home) / "emsdk";

            if (root.empty())
                return false;

            std::error_code ec;
            return std::filesystem::is_regular_file(
                root / "upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake",
                ec);
        }

        bool IsEmscriptenAvailable()
        {
            if (HasEmsdkToolchain())
                return true;

            ProcessOptions opts;
            opts.timeoutMs = 3000;
            opts.captureOutput = true;
            const ProcessResult probe = RunProcess("emcc", {"--version"}, opts);
            return probe.started && probe.exitCode == 0;
        }

        bool CheckDirectoryWritable(const std::filesystem::path &dest, std::string &outError)
        {
            if (dest.empty())
            {
                outError = "Destination folder is empty.";
                return false;
            }

            std::error_code ec;
            const std::filesystem::path normalized = NormalizeDirectoryPath(dest);
            if (std::filesystem::exists(normalized, ec) && !std::filesystem::is_directory(normalized, ec))
            {
                outError = "Destination path exists and is a file, not a directory.";
                return false;
            }

            std::filesystem::path probeDir = normalized;
            while (!probeDir.empty() && !std::filesystem::exists(probeDir, ec))
            {
                const std::filesystem::path parent = probeDir.parent_path();
                if (parent == probeDir)
                {
                    outError = "Destination drive or root directory does not exist.";
                    return false;
                }

                probeDir = parent;
            }

            if (probeDir.empty() || !std::filesystem::is_directory(probeDir, ec))
            {
                outError = "Destination parent directory does not exist.";
                return false;
            }

            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            const std::filesystem::path probeFile =
                probeDir / (".phasma_write_probe_" + std::to_string(stamp) + ".tmp");

            {
                std::ofstream out(probeFile, std::ios::binary | std::ios::trunc);
                if (!out)
                {
                    outError = "Destination directory is not writable: " + PathUtf8(probeDir);
                    return false;
                }
            }

            std::filesystem::remove(probeFile, ec);
            return true;
        }

        // Replacing a folder deletes everything in it, so only a missing, empty or earlier build folder qualifies.
        bool CanReplaceFolder(const std::filesystem::path &folder)
        {
            std::error_code ec;
            const std::filesystem::file_status status = std::filesystem::status(folder, ec);
            if (status.type() == std::filesystem::file_type::not_found)
                return true;

            if (!std::filesystem::is_directory(status))
                return false;

            if (std::filesystem::is_regular_file(folder / kBuildMarkerFileName, ec))
                return true;

            const bool empty = std::filesystem::is_empty(folder, ec);
            return !ec && empty;
        }

        bool WriteBuildMarker(const std::filesystem::path &folder)
        {
            std::ofstream out(folder / kBuildMarkerFileName, std::ios::binary | std::ios::trunc);
            out << "Created by Phasma Build Game. The next build to this folder replaces everything in it.\n";
            out.close();
            return !out.fail();
        }

        void CountExistingFiles(const std::filesystem::path &dest, size_t &outCount, bool &outCapped)
        {
            outCount = 0;
            outCapped = false;

            std::error_code ec;
            if (!std::filesystem::is_directory(dest, ec))
                return;

            std::filesystem::recursive_directory_iterator it(
                dest,
                std::filesystem::directory_options::skip_permission_denied,
                ec);
            std::filesystem::recursive_directory_iterator end;

            while (!ec && it != end)
            {
                std::error_code entryEc;
                if (it->is_regular_file(entryEc))
                {
                    ++outCount;
                    if (outCount >= kMaxOverwriteScanEntries)
                    {
                        outCapped = true;
                        break;
                    }
                }

                it.increment(ec);
            }
        }

        struct CancellableProcessResult
        {
            bool started = false;
            bool cancelled = false;
            int exitCode = -1;
        };

#if defined(PE_WIN32)
        // Ends every process in the job and waits, up to 5 seconds, until the job is empty.
        void TerminateJobTree(HANDLE job)
        {
            TerminateJobObject(job, 1);

            for (int i = 0; i < 100; ++i)
            {
                JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
                const BOOL queried = QueryInformationJobObject(job,
                                                               JobObjectBasicAccountingInformation,
                                                               &accounting,
                                                               sizeof(accounting),
                                                               nullptr);
                if (!queried || accounting.ActiveProcesses == 0)
                    return;

                Sleep(50);
            }
        }
#endif

        CancellableProcessResult RunCancellableProcess(const std::filesystem::path &exe,
                                                       const std::vector<std::string> &args,
                                                       const std::filesystem::path &workingDir,
                                                       const std::atomic<bool> &cancelRequested,
                                                       const std::function<void(const std::string &)> &onOutput)
        {
            CancellableProcessResult result;

#if defined(PE_WIN32)
            std::wstring application = exe.wstring();
            if (!exe.has_parent_path())
            {
                wchar_t resolved[MAX_PATH]{};
                if (!SearchPathW(nullptr, application.c_str(), L".exe", MAX_PATH, resolved, nullptr))
                    return result;

                application = resolved;
            }

            std::wstring commandLine = QuoteWindowsArg(application);
            for (const std::string &arg : args)
                commandLine += L' ' + QuoteWindowsArg(PathFromUtf8(arg).wstring());

            std::vector<wchar_t> cmdBuffer(commandLine.begin(), commandLine.end());
            cmdBuffer.push_back(L'\0');

            HANDLE readPipe = nullptr;
            HANDLE writePipe = nullptr;
            PROCESS_INFORMATION procInfo{};
            BOOL created = FALSE;

            {
                static std::mutex spawnMutex;
                std::lock_guard spawnLock(spawnMutex);

                SECURITY_ATTRIBUTES inheritable{};
                inheritable.nLength = sizeof(inheritable);
                inheritable.bInheritHandle = TRUE;
                if (!CreatePipe(&readPipe, &writePipe, &inheritable, 0))
                    return result;

                SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

                SIZE_T attributeBytes = 0;
                InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
                std::vector<char> attributeBuffer(attributeBytes);
                auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
                const bool initialized = InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes);
                const bool listed = initialized && UpdateProcThreadAttribute(attributes,
                                                                             0,
                                                                             PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                                             &writePipe,
                                                                             sizeof(writePipe),
                                                                             nullptr,
                                                                             nullptr);
                if (!listed)
                {
                    if (initialized)
                        DeleteProcThreadAttributeList(attributes);

                    CloseHandle(readPipe);
                    CloseHandle(writePipe);
                    return result;
                }

                STARTUPINFOEXW startup{};
                startup.lpAttributeList = attributes;
                startup.StartupInfo.cb = sizeof(startup);
                startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                startup.StartupInfo.hStdOutput = writePipe;
                startup.StartupInfo.hStdError = writePipe;
                startup.StartupInfo.hStdInput = nullptr;

                const std::wstring cwdW = workingDir.empty() ? std::wstring() : workingDir.wstring();
                const wchar_t *cwdPtr = cwdW.empty() ? nullptr : cwdW.c_str();

                created = CreateProcessW(application.c_str(),
                                         cmdBuffer.data(),
                                         nullptr,
                                         nullptr,
                                         TRUE,
                                         CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                         nullptr,
                                         cwdPtr,
                                         &startup.StartupInfo,
                                         &procInfo);

                DeleteProcThreadAttributeList(attributes);
                CloseHandle(writePipe);
            }

            if (!created)
            {
                CloseHandle(readPipe);
                return result;
            }

            // The job holds the tools the child starts too (cmake, ninja, the player), so a cancel or an editor
            // crash ends all of them. The child stays suspended until it is in the job, so none can escape.
            const HANDLE job = CreateJobObjectW(nullptr, nullptr);
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            const bool contained =
                job &&
                SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
                AssignProcessToJobObject(job, procInfo.hProcess);

            if (!contained || ResumeThread(procInfo.hThread) == static_cast<DWORD>(-1))
            {
                TerminateProcess(procInfo.hProcess, 1);
                if (job)
                    CloseHandle(job);

                CloseHandle(readPipe);
                CloseHandle(procInfo.hThread);
                CloseHandle(procInfo.hProcess);
                return result;
            }

            result.started = true;

            auto drainPipe = [&]()
            {
                char buf[4096];
                DWORD available = 0;
                while (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) && available > 0)
                {
                    DWORD bytesRead = 0;
                    const DWORD toRead = (std::min)(available, static_cast<DWORD>(sizeof(buf)));
                    if (!ReadFile(readPipe, buf, toRead, &bytesRead, nullptr) || bytesRead == 0)
                        break;

                    onOutput(std::string(buf, bytesRead));
                }
            };

            while (true)
            {
                drainPipe();

                if (cancelRequested.load())
                {
                    result.cancelled = true;
                    TerminateJobTree(job);
                    // The job can read empty just before the child has closed its files in the staging folder.
                    WaitForSingleObject(procInfo.hProcess, 5000);
                    break;
                }

                const DWORD waitRes = WaitForSingleObject(procInfo.hProcess, 50);
                if (waitRes == WAIT_OBJECT_0)
                    break;
            }

            drainPipe();

            if (!result.cancelled)
            {
                DWORD exitCode = 1;
                if (GetExitCodeProcess(procInfo.hProcess, &exitCode))
                    result.exitCode = static_cast<int>(exitCode);

                // A finished build leaves alone whatever its tools keep running, such as a compiler server.
                limits.BasicLimitInformation.LimitFlags = 0;
                SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
            }

            CloseHandle(job);
            CloseHandle(readPipe);
            CloseHandle(procInfo.hThread);
            CloseHandle(procInfo.hProcess);
            return result;
#else
            int pipefd[2]{-1, -1};
            if (pipe(pipefd) != 0)
                return result;

            fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
            fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);

            const std::string exeUtf8 = PathUtf8(exe);
            std::vector<std::string> storage;
            storage.reserve(args.size() + 1);
            storage.push_back(exeUtf8);
            for (const std::string &arg : args)
                storage.push_back(arg);

            std::vector<char *> argvPtrs;
            argvPtrs.reserve(storage.size() + 1);
            for (std::string &s : storage)
                argvPtrs.push_back(s.data());
            argvPtrs.push_back(nullptr);

            const pid_t pid = fork();
            if (pid < 0)
            {
                close(pipefd[0]);
                close(pipefd[1]);
                return result;
            }

            if (pid == 0)
            {
                // Its own process group, so a cancel reaches the tools it starts too.
                setpgid(0, 0);
                close(pipefd[0]);
                dup2(pipefd[1], STDOUT_FILENO);
                dup2(pipefd[1], STDERR_FILENO);
                close(pipefd[1]);

                if (!workingDir.empty())
                    (void)chdir(PathUtf8(workingDir).c_str());

                execvp(exeUtf8.c_str(), argvPtrs.data());
                _exit(127);
            }

            // Set from both sides: whichever runs first, the group exists before a cancel signals it.
            setpgid(pid, pid);
            close(pipefd[1]);
            result.started = true;

            const int flags = fcntl(pipefd[0], F_GETFL, 0);
            if (flags >= 0)
                fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

            auto drainPipe = [&]()
            {
                char buf[4096];
                while (true)
                {
                    const ssize_t n = read(pipefd[0], buf, sizeof(buf));
                    if (n <= 0)
                        break;

                    onOutput(std::string(buf, static_cast<size_t>(n)));
                }
            };

            int status = 0;
            bool exited = false;
            while (!exited)
            {
                pollfd pfd{};
                pfd.fd = pipefd[0];
                pfd.events = POLLIN;
                (void)poll(&pfd, 1, 50);

                drainPipe();

                if (cancelRequested.load())
                {
                    result.cancelled = true;
                    kill(-pid, SIGTERM);
                    for (int i = 0; i < 20; ++i)
                    {
                        if (waitpid(pid, &status, WNOHANG) == pid)
                        {
                            exited = true;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }

                    // The rest of the group can outlive its leader.
                    kill(-pid, SIGKILL);
                    if (!exited)
                    {
                        waitpid(pid, &status, 0);
                        exited = true;
                    }

                    break;
                }

                const pid_t done = waitpid(pid, &status, WNOHANG);
                if (done == pid)
                    exited = true;
            }

            drainPipe();
            close(pipefd[0]);

            if (!result.cancelled && WIFEXITED(status))
                result.exitCode = WEXITSTATUS(status);

            return result;
#endif
        }
#endif
    } // namespace

    BuildGameDialog::BuildGameDialog()
        : Widget("Build Game")
    {
        m_open = false;
    }

    BuildGameDialog::~BuildGameDialog()
    {
        CancelBuild();
        JoinBuildThread();
    }

    void BuildGameDialog::Open()
    {
        m_open = true;
        m_focusWindow = true;

#if !defined(PE_WEB)
        if (!m_destinationInitialized)
            ResetDefaultDestination();

        RefreshValidation();
#endif
    }

    bool BuildGameDialog::OpenAndConfigure(const std::string &outputDir, bool startBuild)
    {
        m_open = true;
        m_focusWindow = true;

#if !defined(PE_WEB)
        if (!outputDir.empty())
        {
            std::snprintf(m_destinationBuf, sizeof(m_destinationBuf), "%s", outputDir.c_str());
            m_destinationInitialized = true;
        }
        else if (!m_destinationInitialized)
        {
            ResetDefaultDestination();
        }

        RefreshValidation();

        if (startBuild && !m_building.load() && m_validation.blockingErrors.empty())
        {
            StartBuild();
            return m_building.load();
        }
#else
        (void)outputDir;
        (void)startBuild;
#endif
        return false;
    }

    void BuildGameDialog::ResetDefaultDestination()
    {
#if !defined(PE_WEB)
        const ProjectSelection selection = ResolveProjectSelection();
        const std::filesystem::path exeDir = NormalizeAbsolute(std::filesystem::path(Path::Executable));
        const std::filesystem::path rawRoot =
            selection.project.root.empty() ? exeDir : selection.project.root;
        const std::filesystem::path projectRoot = NormalizeAbsolute(rawRoot);
        const std::filesystem::path parent = projectRoot.parent_path();
        const std::string leaf = PathUtf8(projectRoot.filename());
        const std::string folderName = leaf.empty() ? std::string("PhasmaBuilds") : (leaf + "-Builds");

        auto isValidBase = [&](const std::filesystem::path &candidate) -> bool
        {
            if (candidate.empty())
                return false;

            const std::filesystem::path norm = NormalizeAbsolute(candidate);
            if (norm == norm.root_path())
                return false;

            if (!projectRoot.empty() && (IsWithin(norm, projectRoot) || IsWithin(projectRoot, norm)))
                return false;

            if (!exeDir.empty() && (IsWithin(norm, exeDir) || IsWithin(exeDir, norm)))
                return false;

            return true;
        };

        std::filesystem::path buildsBase;
        if (!parent.empty() && parent != projectRoot)
        {
            const std::filesystem::path projectSibling = parent / PathFromUtf8(folderName);
            if (isValidBase(projectSibling))
                buildsBase = projectSibling;
        }

        if (buildsBase.empty() && !exeDir.empty())
        {
            const std::filesystem::path exeParent = exeDir.parent_path();
            if (!exeParent.empty() && exeParent != exeDir)
            {
                const std::filesystem::path exeSibling = exeParent / PathFromUtf8(folderName);
                if (isValidBase(exeSibling))
                    buildsBase = exeSibling;
            }
        }

        if (buildsBase.empty())
        {
            std::error_code ec;
            const std::filesystem::path tempDir = std::filesystem::temp_directory_path(ec);
            buildsBase = (ec ? std::filesystem::path(".") : tempDir) / "PhasmaBuilds" / PathFromUtf8(folderName);
        }

        const std::filesystem::path defaultDest =
            NormalizeDirectoryPath(buildsBase / TargetId(static_cast<int>(m_target)));

        const std::string utf8 = PathUtf8(defaultDest);
        std::snprintf(m_destinationBuf, sizeof(m_destinationBuf), "%s", utf8.c_str());
        m_destinationInitialized = true;
#endif
    }

    void BuildGameDialog::RefreshValidation(bool recheckTools)
    {
#if !defined(PE_WEB)
        ValidationReport report;
        report.checked = true;
        report.projectSelection = ResolveProjectSelection();

        const ProjectConfig &project = report.projectSelection.project;
        std::error_code ec;

        const std::filesystem::path manifestPath =
            project.manifestPath.empty() ? ProjectConfig::DefaultManifestPath(project.root) : project.manifestPath;
        report.hasValidManifest =
            !project.root.empty() &&
            std::filesystem::is_directory(project.root, ec) &&
            std::filesystem::is_regular_file(manifestPath, ec);

        if (!report.hasValidManifest)
        {
            report.blockingErrors.push_back(
                "No valid project manifest (phasma_project.json) found for the active project.");
        }

        report.startupScenePath = project.ResolveStartupScene();
        report.startupSceneExists =
            !report.startupScenePath.empty() && std::filesystem::is_regular_file(report.startupScenePath, ec);
        if (!report.startupSceneExists)
        {
            report.blockingErrors.push_back(
                "Startup scene not found on disk: " +
                (report.startupScenePath.empty() ? std::string("(not configured)") : PathUtf8(report.startupScenePath)));
        }

        const std::filesystem::path exeDir = std::filesystem::path(Path::Executable);
        report.exporterPath = exeDir / ExporterBinaryName();
        report.playerPath = exeDir / PlayerBinaryName();
        report.corePath = FindCoreLibraryInDir(exeDir);
        report.runtimeAssetsPath = exeDir / "RuntimeAssets";
#if defined(PE_WIN32)
        // tools/bake_web_shaders.py, a step of the web export, only knows the Windows player and its DLL.
        report.webScriptPath = FindWebExportScript(exeDir);
#endif
        report.webScriptAvailable = !report.webScriptPath.empty();

        if (!report.webScriptAvailable && m_target == Target::Web)
            m_target = Target::Desktop;

        if (!std::filesystem::is_regular_file(report.exporterPath, ec))
            report.blockingErrors.push_back("Missing dependency: " + ExporterBinaryName() + " beside editor executable.");

        if (m_target == Target::Desktop)
        {
            if (!std::filesystem::is_regular_file(report.playerPath, ec))
                report.blockingErrors.push_back("Missing dependency: " + PlayerBinaryName() + " beside editor executable.");

            if (report.corePath.empty())
                report.blockingErrors.push_back("Missing dependency: PhasmaCore library beside editor executable.");
        }
        else if (m_target == Target::Web)
        {
            if (!m_emscriptenChecked || recheckTools)
            {
                m_emscriptenAvailable = IsEmscriptenAvailable();
                m_emscriptenChecked = true;
            }

            if (!m_emscriptenAvailable)
            {
                report.blockingErrors.push_back(
                    "Missing prerequisite for Web target: emsdk / emcc not detected in environment.");
            }
        }

        if (!std::filesystem::is_directory(report.runtimeAssetsPath, ec))
            report.blockingErrors.push_back("Missing dependency: RuntimeAssets folder beside editor executable.");

        const std::filesystem::path destPath = PathFromUtf8(m_destinationBuf);
        std::string writeError;
        report.destinationWritable = CheckDirectoryWritable(destPath, writeError);
        if (!report.destinationWritable)
            report.blockingErrors.push_back(writeError);

        if (!destPath.empty())
        {
            const std::filesystem::path normDest = NormalizeAbsolute(destPath);
            const std::filesystem::path normExeDir = NormalizeAbsolute(exeDir);
            const bool hasProjectRoot = !project.root.empty();
            const std::filesystem::path normProjectRoot =
                hasProjectRoot ? NormalizeAbsolute(project.root) : std::filesystem::path();

            const bool isRoot = normDest == normDest.root_path();
            const bool overlapsProject =
                hasProjectRoot && (IsWithin(normDest, normProjectRoot) || IsWithin(normProjectRoot, normDest));
            const bool overlapsEngine = IsWithin(normDest, normExeDir) || IsWithin(normExeDir, normDest);

            if (isRoot || overlapsProject || overlapsEngine)
            {
                report.blockingErrors.push_back(
                    "Destination must not be a drive root or overlap the project or engine directory.");
            }

            report.destinationExists = std::filesystem::is_directory(normDest, ec);
            report.destinationReplaceable = CanReplaceFolder(normDest);
            if (report.destinationWritable && !report.destinationReplaceable)
                report.blockingErrors.push_back(kDestinationRefused);

            if (report.destinationExists && report.destinationReplaceable)
                CountExistingFiles(normDest, report.existingFileCount, report.existingFileCountCapped);
        }

        if (!report.projectSelection.warning.empty())
            report.warnings.push_back(report.projectSelection.warning);

        m_validation = std::move(report);
#else
        (void)recheckTools;
#endif
    }

    void BuildGameDialog::JoinBuildThread()
    {
        if (m_buildThread.joinable())
            m_buildThread.join();
    }

    void BuildGameDialog::CancelBuild()
    {
        if (m_building.load())
            m_cancelRequested.store(true);
    }

    void BuildGameDialog::AppendLogText(const std::string &text)
    {
        if (text.empty())
            return;

        std::lock_guard lock(m_stateMutex);
        m_buildLog += text;
        if (m_buildLog.size() > kMaxBuildLogBytes)
        {
            const size_t excess = m_buildLog.size() - kMaxBuildLogBytes;
            const size_t newlinePos = m_buildLog.find('\n', excess);
            const size_t trimCount = (newlinePos != std::string::npos) ? (newlinePos + 1) : excess;
            m_buildLog.erase(0, trimCount);
        }

        ++m_logRevision;
    }

    void BuildGameDialog::StartBuild()
    {
#if !defined(PE_WEB)
        if (m_building.load())
            return;

        RefreshValidation();
        if (!m_validation.blockingErrors.empty())
            return;

        JoinBuildThread();

        const std::filesystem::path projectRoot = m_validation.projectSelection.project.root;
        const std::filesystem::path destination = NormalizeAbsolute(PathFromUtf8(m_destinationBuf));
        const std::filesystem::path exporterExe = m_validation.exporterPath;
        const std::filesystem::path webScriptPath = m_validation.webScriptPath;
        const Target target = m_target;

        {
            std::lock_guard lock(m_stateMutex);
            m_buildState = BuildState::Running;
            m_statusMessage = "Packaging game...";
            m_buildLog.clear();
            ++m_logRevision;
            m_lastBuiltOutput.clear();
        }

        m_cancelRequested.store(false);
        m_building.store(true);

        m_buildThread = std::thread(&BuildGameDialog::RunBuildWorker,
                                    this,
                                    projectRoot,
                                    destination,
                                    exporterExe,
                                    webScriptPath,
                                    target);
#endif
    }

    void BuildGameDialog::RunBuildWorker(std::filesystem::path projectRoot,
                                         std::filesystem::path destination,
                                         std::filesystem::path exporterExe,
                                         std::filesystem::path webScriptPath,
                                         Target target)
    {
#if !defined(PE_WEB)
        const std::filesystem::path normDest = NormalizeDirectoryPath(destination);
        const std::filesystem::path parentDir = normDest.parent_path();
        const std::string leafName = PathUtf8(normDest.filename());
        const std::filesystem::path stagingDir = parentDir / PathFromUtf8(leafName + ".__staging");
        const std::filesystem::path stagedBuild = stagingDir / "build";
        const std::filesystem::path prevDir = parentDir / PathFromUtf8(leafName + ".__prev");

        auto finish = [&](BuildState state, const std::string &message, const std::filesystem::path &builtOut = {})
        {
            {
                std::lock_guard lock(m_stateMutex);
                m_buildState = state;
                m_statusMessage = message;
                if (state == BuildState::Succeeded)
                {
                    m_lastBuiltOutput = builtOut;
                    m_lastBuiltTarget = target;
                }
            }

            m_building.store(false);
            m_validationDirty.store(true);
        };

        std::error_code ec;
        if (!parentDir.empty())
        {
            std::filesystem::create_directories(parentDir, ec);
            if (ec)
            {
                finish(BuildState::Failed, "Failed to create output parent directory: " + ec.message());
                return;
            }
        }

        for (const std::filesystem::path &workDir : {stagingDir, prevDir})
        {
            if (!CanReplaceFolder(workDir))
            {
                finish(BuildState::Failed,
                       "Build Game needs the folder name " + PathUtf8(workDir) +
                           ", which holds files it did not create. Move that folder or choose another destination.");
                return;
            }
        }

        // The marker goes in first, so the next build recognises a staging folder that a crash left behind.
        std::filesystem::remove_all(stagingDir, ec);
        std::filesystem::create_directories(stagingDir, ec);
        if (!WriteBuildMarker(stagingDir))
        {
            finish(BuildState::Failed, "Could not write to the staging folder " + PathUtf8(stagingDir) + ".");
            return;
        }

        std::filesystem::path processExe;
        std::vector<std::string> args;
        std::string toolLabel;

        if (target == Target::Web)
        {
            processExe = PathFromUtf8(PythonBinaryName());
            toolLabel = "export_web.py";
            args = {
                PathUtf8(webScriptPath),
                "--project",
                PathUtf8(projectRoot),
                "--output",
                PathUtf8(stagedBuild),
                "--desktop",
                PathUtf8(exporterExe.parent_path()),
            };
        }
        else
        {
            processExe = exporterExe;
            toolLabel = "PhasmaExport";
            args = {
                "--project",
                PathUtf8(projectRoot),
                "--output",
                PathUtf8(stagedBuild),
                "--target",
                TargetId(static_cast<int>(target)),
                "--force",
            };
        }

        std::string commandLineLog = "Running: " + PathUtf8(processExe);
        for (const std::string &arg : args)
            commandLineLog += " " + arg;
        commandLineLog += "\n";
        AppendLogText(commandLineLog);

        const CancellableProcessResult proc = RunCancellableProcess(
            processExe,
            args,
            exporterExe.parent_path(),
            m_cancelRequested,
            [this](const std::string &chunk)
            {
                AppendLogText(chunk);
            });

        if (proc.cancelled || m_cancelRequested.load())
        {
            std::filesystem::remove_all(stagingDir, ec);
            finish(BuildState::Cancelled, "Build cancelled. Existing destination was left untouched.");
            return;
        }

        if (!proc.started)
        {
            std::filesystem::remove_all(stagingDir, ec);
            finish(BuildState::Failed, "Failed to launch " + toolLabel + ". Last good build was kept.");
            return;
        }

        if (proc.exitCode != 0)
        {
            std::filesystem::remove_all(stagingDir, ec);
            finish(BuildState::Failed,
                   toolLabel + " exited with code " + std::to_string(proc.exitCode) +
                       ". Last good build was kept.");
            return;
        }

        if (target == Target::Desktop)
        {
            const std::filesystem::path stagedPlayer = stagedBuild / PlayerBinaryName();
            if (!std::filesystem::is_regular_file(stagedPlayer, ec))
            {
                std::filesystem::remove_all(stagingDir, ec);
                finish(BuildState::Failed,
                       "Exporter did not produce " + PlayerBinaryName() + ". Last good build was kept.");
                return;
            }
        }
        else if (target == Target::Web)
        {
            const std::filesystem::path stagedHtml = stagedBuild / "PhasmaPlayer.html";
            if (!std::filesystem::is_regular_file(stagedHtml, ec))
            {
                std::filesystem::remove_all(stagingDir, ec);
                finish(BuildState::Failed,
                       "Web export did not produce PhasmaPlayer.html. Last good build was kept.");
                return;
            }
        }

        if (!WriteBuildMarker(stagedBuild))
        {
            std::filesystem::remove_all(stagingDir, ec);
            finish(BuildState::Failed, "Could not write to the finished build. Last good build was kept.");
            return;
        }

        // Checked again here: both folders can have changed while the build ran.
        if (CanReplaceFolder(prevDir))
            std::filesystem::remove_all(prevDir, ec);

        if (!CanReplaceFolder(normDest))
        {
            std::filesystem::remove_all(stagingDir, ec);
            finish(BuildState::Failed, kDestinationRefused);
            return;
        }

        ec.clear();
        const bool hadExisting = std::filesystem::exists(normDest, ec);
        if (hadExisting)
        {
            std::filesystem::rename(normDest, prevDir, ec);
            if (ec)
            {
                std::filesystem::remove_all(stagingDir, ec);
                finish(BuildState::Failed,
                       "Could not replace existing destination (files may be in use). Last good build was kept.");
                return;
            }
        }

        std::filesystem::rename(stagedBuild, normDest, ec);
        if (ec)
        {
            const std::string renameError = ec.message();
            if (hadExisting)
            {
                std::error_code rollbackEc;
                std::filesystem::rename(prevDir, normDest, rollbackEc);
            }

            std::error_code cleanupEc;
            std::filesystem::remove_all(stagingDir, cleanupEc);
            finish(BuildState::Failed,
                   "Failed to finalize build output (" + renameError + "). Last good build was kept.");
            return;
        }

        std::error_code cleanupEc;
        std::filesystem::remove_all(stagingDir, cleanupEc);
        if (hadExisting)
            std::filesystem::remove_all(prevDir, cleanupEc);

        finish(BuildState::Succeeded, "Build succeeded.", normDest);
#else
        (void)projectRoot;
        (void)destination;
        (void)exporterExe;
        (void)webScriptPath;
        (void)target;
#endif
    }

    void BuildGameDialog::DrawWebFallback()
    {
        ImGui::TextWrapped(
            "Standalone game packaging (PhasmaExport) runs in the desktop editor. "
            "In the web editor, you can download the current scene file instead.");
        ImGui::Spacing();
        if (ImGui::Button("Download Scene (.pescene)"))
        {
            if (m_gui)
                m_gui->InvokeEditorAction("file.export_scene", "{}");
        }
        ui::ItemTooltip("Download the current scene as a .pescene file.");
    }

    void BuildGameDialog::DrawValidationSummary()
    {
        ImGui::SeparatorText("Pre-Build Validation");

        if (Scene *scene = CurrentScene())
        {
            if (scene->IsDirty())
            {
                ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning),
                                   "The currently open scene has unsaved changes.");
                ImGui::SameLine();
                if (ImGui::SmallButton("Save Scene Now"))
                {
                    if (m_gui)
                        m_gui->InvokeEditorAction("file.save_scene", "{}");
                    RefreshValidation();
                }
                ui::ItemTooltip("Save the current scene to disk so the packaged build includes your latest edits.");
            }
        }

        const ProjectConfig &project = m_validation.projectSelection.project;
        ImGui::TextDisabled("Project:");
        ImGui::SameLine();
        ImGui::TextWrapped("%s", project.root.empty() ? "(None)" : PathUtf8(project.root).c_str());

        ImGui::TextDisabled("Startup Scene:");
        ImGui::SameLine();
        if (m_validation.startupSceneExists)
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Success),
                               "%s",
                               PathUtf8(m_validation.startupScenePath).c_str());
        }
        else
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Error),
                               "%s",
                               m_validation.startupScenePath.empty()
                                   ? "(Not configured)"
                                   : PathUtf8(m_validation.startupScenePath).c_str());
        }

        ImGui::PushTextWrapPos(0.0f);
        if (m_validation.destinationReplaceable && m_validation.existingFileCount > 0)
        {
            const std::string countText =
                std::to_string(m_validation.existingFileCount) + (m_validation.existingFileCountCapped ? "+" : "");
            ImGui::TextColored(
                ui::StatusColor(ui::StatusTone::Warning),
                "Overwrite impact: the previous build's folder, including any files added to it, is replaced "
                "(%s file(s)) if the new build succeeds. It is kept if the build fails.",
                countText.c_str());
        }

        for (const std::string &warning : m_validation.warnings)
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning), "Warning: %s", warning.c_str());

        if (m_validation.blockingErrors.empty())
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Success), "Ready to package.");
        }
        else
        {
            for (const std::string &err : m_validation.blockingErrors)
                ImGui::TextColored(ui::StatusColor(ui::StatusTone::Error), "Error: %s", err.c_str());
        }
        ImGui::PopTextWrapPos();
    }

    void BuildGameDialog::DrawBuildProgressAndResult()
    {
        BuildState state = BuildState::Idle;
        std::string statusMessage;
        std::filesystem::path builtOutput;
        Target builtTarget = Target::Desktop;

        {
            std::lock_guard lock(m_stateMutex);
            state = m_buildState;
            statusMessage = m_statusMessage;
            if (m_logRevision != m_cachedUiLogRevision)
            {
                m_cachedUiLog = m_buildLog;
                m_cachedUiLogRevision = m_logRevision;
            }
            builtOutput = m_lastBuiltOutput;
            builtTarget = m_lastBuiltTarget;
        }

        if (state == BuildState::Idle)
            return;

        ImGui::Spacing();
        ImGui::SeparatorText("Build Output");

        if (state == BuildState::Running)
        {
            const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0f);
            ImGui::ProgressBar(pulse, ImVec2(-1.0f, 0.0f), statusMessage.c_str());
        }
        else if (state == BuildState::Succeeded)
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Success), "%s", statusMessage.c_str());
            ImGui::TextDisabled("Output:");
            ImGui::SameLine();
            ImGui::TextWrapped("%s", PathUtf8(builtOutput).c_str());

#if !defined(PE_WEB)
            if (ImGui::Button("Open Output Folder"))
                GUIState::OpenExternalPath(PathUtf8(builtOutput));
            ui::ItemTooltip("Open the packaged build folder in your system file manager.");

            if (builtTarget == Target::Desktop)
            {
                ImGui::SameLine();
                if (ImGui::Button("Run Built Game"))
                {
                    const std::filesystem::path playerExe = builtOutput / PlayerBinaryName();
                    ProcessOptions opts;
                    opts.workingDirectory = builtOutput;
                    opts.detach = true;
                    const ProcessResult launch = RunProcess(playerExe, {}, opts);
                    if (!launch.started)
                        PE_WARN("[BuildGame] Failed to launch built game: %s", PathUtf8(playerExe).c_str());
                }
                ui::ItemTooltip("Launch the standalone built player directly from the output folder.");
            }
#endif
        }
        else if (state == BuildState::Failed || state == BuildState::Cancelled)
        {
            const ui::StatusTone tone =
                state == BuildState::Cancelled ? ui::StatusTone::Warning : ui::StatusTone::Error;
            ImGui::TextColored(ui::StatusColor(tone), "%s", statusMessage.c_str());

            if (ImGui::Button("Retry"))
                StartBuild();
            ui::ItemTooltip("Re-check prerequisites and run the build again.");
        }

        if (!m_cachedUiLog.empty())
        {
            ImGui::Spacing();
            ImGui::BeginChild("BuildGameLog", ImVec2(0.0f, 160.0f), ImGuiChildFlags_Borders);
            ImGui::TextUnformatted(m_cachedUiLog.c_str());
            if (m_autoScrollLog && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 8.0f)
                ImGui::SetScrollHereY(1.0f);
            ImGui::EndChild();
        }
    }

    void BuildGameDialog::Update()
    {
        if (!m_open)
            return;

        if (m_focusWindow)
        {
            ImGui::SetNextWindowFocus();
            m_focusWindow = false;
        }

        ImGui::SetNextWindowSize(ImVec2(620.0f, 520.0f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin(m_name.c_str(), &m_open, ImGuiWindowFlags_NoDocking))
        {
            ImGui::End();
            return;
        }

#if defined(PE_WEB)
        DrawWebFallback();
#else
        if (!m_destinationInitialized)
            ResetDefaultDestination();
        if (!m_validation.checked || m_validationDirty.exchange(false))
            RefreshValidation();

        const bool building = m_building.load();

        ImGui::SeparatorText("Target");
        ImGui::BeginDisabled(building);
        int targetInt = static_cast<int>(m_target);
        if (ImGui::RadioButton("Desktop", &targetInt, static_cast<int>(Target::Desktop)))
        {
            m_target = Target::Desktop;
            ResetDefaultDestination();
            RefreshValidation();
        }
        ui::ItemTooltip("Package a standalone desktop build using PhasmaExport.");

        if (m_validation.webScriptAvailable)
        {
            ImGui::SameLine();
            if (ImGui::RadioButton("Web", &targetInt, static_cast<int>(Target::Web)))
            {
                m_target = Target::Web;
                ResetDefaultDestination();
                RefreshValidation();
            }
            ui::ItemTooltip("Package a browser-ready WebGPU build using tools/export_web.py.");
        }
#if !defined(PE_WIN32)
        ImGui::SameLine();
        ImGui::TextDisabled("Web builds need the Windows editor: their shader bake runs the Windows player.");
#endif

        ImGui::Spacing();
        ImGui::SeparatorText("Destination");

        const float browseWidth = ui::DialogButtonSize("Browse...", 5.5f).x;
        ImGui::SetNextItemWidth(-(browseWidth + ImGui::GetStyle().ItemSpacing.x));
        ImGui::InputText("##BuildDestination", m_destinationBuf, sizeof(m_destinationBuf));
        if (ImGui::IsItemDeactivatedAfterEdit())
            RefreshValidation();

        ImGui::SameLine();
        if (ImGui::Button("Browse...", ImVec2(browseWidth, 0.0f)))
        {
            if (m_gui)
            {
                if (auto *fs = m_gui->GetWidget<FileSelector>())
                {
                    fs->OpenFolderSelection(
                        [this](const std::string &folder)
                        {
                            std::snprintf(m_destinationBuf, sizeof(m_destinationBuf), "%s", folder.c_str());
                            m_destinationInitialized = true;
                            RefreshValidation();
                        },
                        m_destinationBuf);
                }
            }
        }
        ui::ItemTooltip("Choose the output directory for the packaged game.");
        ImGui::EndDisabled();

        ImGui::Spacing();
        DrawValidationSummary();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const bool canBuild = !building && m_validation.blockingErrors.empty();
        ImGui::BeginDisabled(!canBuild);
        if (ImGui::Button("Build Game"))
            StartBuild();
        ImGui::EndDisabled();
        ui::ItemTooltip(canBuild ? "Package the project into the selected destination."
                                 : "Resolve the validation errors above before building.",
                        ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);

        ImGui::SameLine();
        if (building)
        {
            if (ImGui::Button("Cancel"))
                CancelBuild();
            ui::ItemTooltip("Stop the active packaging process and keep the previous build intact.");
        }
        else
        {
            if (ImGui::Button("Re-check"))
                RefreshValidation(true);
            ui::ItemTooltip("Re-run project, dependency, and destination validation.");
        }

        DrawBuildProgressAndResult();
#endif

        ImGui::End();
    }
} // namespace pe
