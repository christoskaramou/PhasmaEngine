// Core Interactive Engine for PhasmaEngine Rendering & RHI Refresher
(function () {
  const STORAGE_KEY = 'pe_rendering_refresher_v1';
  const READ_KEY = 'pe_rendering_read_v1';

  const appState = {
    view: 'home', // 'home' | 'module' | 'labs' | 'pelabs' | 'audit' | 'exam' | 'missed' | 'search'
    activeModuleId: null,
    chapterMode: 'lesson', // 'lesson' | 'quiz' (Learn FIRST, Quiz SECOND!)
    lessonPageIdx: 0,
    queue: [],
    qIndex: 0,
    progress: loadProgress(), // { [qId]: { status: 'correct'|'wrong', rusty: bool, attempts: num } }
    readPages: loadReadPages(), // { [`${modId}:${pageIdx}`]: true }
    interaction: {}, // ephemeral UI state for current question
    exam: null // { active, secondsLeft, timerId, results: { [qId]: bool }, finished }
  };

  function loadProgress() {
    try {
      return JSON.parse(localStorage.getItem(STORAGE_KEY) || '{}');
    } catch {
      return {};
    }
  }

  function loadReadPages() {
    try {
      return JSON.parse(localStorage.getItem(READ_KEY) || '{}');
    } catch {
      return {};
    }
  }

  function saveReadPages() {
    try {
      localStorage.setItem(READ_KEY, JSON.stringify(appState.readPages));
    } catch { /* ignore */ }
    updateSidebarStats();
  }

  function markPageRead(modId, pageIdx) {
    appState.readPages[`${modId}:${pageIdx}`] = true;
    saveReadPages();
  }

  function countModuleReadPages(modId) {
    const lesson = window.PE_LESSONS?.[modId];
    if (!lesson || !lesson.pages) return { read: 0, total: 0 };
    const total = lesson.pages.length;
    let read = 0;
    for (let i = 0; i < total; i++) {
      if (appState.readPages[`${modId}:${i}`]) read++;
    }
    return { read, total };
  }

  function saveProgress() {
    try {
      localStorage.setItem(STORAGE_KEY, JSON.stringify(appState.progress));
    } catch { /* ignore quota errors */ }
    updateSidebarStats();
  }

  function esc(str) {
    return String(str ?? '')
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;');
  }

  function formatInlineCode(str) {
    return esc(str)
      .replace(/`([^`]+)`/g, '<code>$1</code>')
      .replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>');
  }

  function allQuestions() {
    const list = [];
    for (const mod of window.PE_MODULES) {
      for (const q of mod.questions) {
        list.push({ ...q, moduleId: mod.id, moduleTitle: mod.title });
      }
    }
    return list;
  }

  function getFilters() {
    return {
      search: (document.getElementById('searchInput').value || '').trim().toLowerCase(),
      api: document.getElementById('apiFilter').value,
      diff: document.getElementById('diffFilter').value,
      type: document.getElementById('typeFilter').value
    };
  }

  function applyFilters(questions) {
    const f = getFilters();
    return questions.filter(q => {
      if (f.api !== 'all' && !(q.tags || []).includes(f.api)) return false;
      if (f.diff !== 'all' && q.difficulty !== f.diff) return false;
      if (f.type !== 'all' && q.type !== f.type) return false;
      if (f.search) {
        const hay = [
          q.prompt, q.context, q.code, q.explanation, q.peSource, q.aiTrap,
          ...(q.tags || []),
          ...(q.options || []),
          ...(q.codeLines || [])
        ].filter(Boolean).join(' ').toLowerCase();
        if (!hay.includes(f.search)) return false;
      }
      return true;
    });
  }

  function isExamActive() {
    return appState.view === 'exam' && !!(appState.exam && !appState.exam.finished);
  }

  function syncTopbarFilterDisabled() {
    const locked = isExamActive();
    ['searchInput', 'apiFilter', 'diffFilter', 'typeFilter'].forEach(id => {
      const el = document.getElementById(id);
      if (el) el.disabled = locked;
    });
  }

  function stopExamTimer() {
    if (appState.exam && appState.exam.timerId) {
      clearInterval(appState.exam.timerId);
      appState.exam.timerId = null;
    }
  }

  function updateSidebarStats() {
    const qs = allQuestions();
    const total = qs.length;
    let answered = 0;
    let correct = 0;
    let missedCount = 0;
    let auditCount = 0;

    for (const q of qs) {
      if (q.type === 'code-audit' || (q.tags || []).includes('AI-Trap')) auditCount++;
      const p = appState.progress[q.id];
      if (p) {
        if (p.status === 'correct' || p.status === 'wrong') answered++;
        if (p.status === 'correct') correct++;
        if (p.status === 'wrong' || p.rusty) missedCount++;
      }
    }

    const pct = total ? Math.round((correct / total) * 100) : 0;
    const circ = 2 * Math.PI * 26;
    document.getElementById('masteryRingFg').style.strokeDashoffset = String(circ * (1 - pct / 100));
    document.getElementById('masteryPct').textContent = `${pct}%`;
    document.getElementById('masteryCounts').textContent = `${correct} / ${total} mastered`;
    document.getElementById('masteryAccuracy').textContent =
      answered ? `Accuracy: ${Math.round((correct / answered) * 100)}% (${answered} tried)` : 'Accuracy: —';
    document.getElementById('missedCountPill').textContent = String(missedCount);
    document.getElementById('auditCountPill').textContent = String(auditCount);

    const modNav = document.getElementById('moduleNavList');
    modNav.innerHTML = window.PE_MODULES.map((m, idx) => {
      const mTotal = m.questions.length;
      const mDone = m.questions.filter(q => appState.progress[q.id]?.status === 'correct').length;
      const rd = countModuleReadPages(m.id);
      const combinedDenom = mTotal + rd.total;
      const mPct = combinedDenom ? Math.round(((mDone + rd.read) / combinedDenom) * 100) : 0;
      const active = appState.view === 'module' && appState.activeModuleId === m.id;
      return `
        <button class="mod-nav-btn ${active ? 'active' : ''}" data-mod-id="${m.id}">
          <div class="mod-nav-top">
            <span class="mod-nav-title">Ch${idx + 1}. ${esc(m.shortTitle || m.title)}</span>
            <span class="mod-nav-stat">📖${rd.read}/${rd.total} · ✓${mDone}/${mTotal}</span>
          </div>
          <div class="mini-bar"><div class="mini-bar-fill" style="width:${mPct}%"></div></div>
        </button>
      `;
    }).join('');

    modNav.querySelectorAll('[data-mod-id]').forEach(btn => {
      btn.addEventListener('click', () => {
        document.getElementById('sidebar').classList.remove('open');
        openModule(btn.dataset.modId, 'lesson', 0);
      });
    });

    document.querySelectorAll('.nav-btn[data-view]').forEach(btn => {
      btn.classList.toggle('active', btn.dataset.view === appState.view);
    });
  }

  function shuffleIndices(count) {
    const arr = Array.from({ length: count }, (_, i) => i);
    for (let i = arr.length - 1; i > 0; i--) {
      const j = Math.floor(Math.random() * (i + 1));
      [arr[i], arr[j]] = [arr[j], arr[i]];
    }
    return arr;
  }

  function resetInteractionForCurrent() {
    const q = appState.queue[appState.qIndex];
    if (!q) {
      appState.interaction = {};
      return;
    }
    if (appState.view === 'exam' && appState.exam?.interactions?.[q.id]) {
      appState.interaction = appState.exam.interactions[q.id];
      return;
    }
    if (q.type === 'order') {
      // Deterministic non-sorted initial order so user always has to arrange it
      const indexed = q.items.map((text, idx) => ({ text, origIdx: idx }));
      const shuffled = [...indexed];
      for (let i = shuffled.length - 1; i > 0; i--) {
        const j = (i * 7 + q.id.length) % (i + 1);
        [shuffled[i], shuffled[j]] = [shuffled[j], shuffled[i]];
      }
      if (shuffled.every((it, i) => it.origIdx === i) && shuffled.length > 1) {
        [shuffled[0], shuffled[1]] = [shuffled[1], shuffled[0]];
      }
      appState.interaction = { submitted: false, orderItems: shuffled };
    } else if (q.type === 'api-match') {
      const rightShuffled = q.pairs.map((p, idx) => ({ text: p.right, origIdx: idx }));
      for (let i = rightShuffled.length - 1; i > 0; i--) {
        const j = (i * 5 + q.id.length) % (i + 1);
        [rightShuffled[i], rightShuffled[j]] = [rightShuffled[j], rightShuffled[i]];
      }
      appState.interaction = { submitted: false, activeLeft: null, pairings: {}, rightShuffled };
    } else if (q.type === 'multi-select') {
      appState.interaction = { submitted: false, selected: new Set(), optionOrder: shuffleIndices(q.options.length) };
    } else if (q.type === 'code-audit') {
      appState.interaction = { submitted: false, pickedLines: new Set(), pickedReason: null, optionOrder: shuffleIndices(q.options.length) };
    } else {
      appState.interaction = { submitted: false, picked: null, optionOrder: shuffleIndices(q.options.length) };
    }
    if (appState.view === 'exam' && appState.exam) {
      appState.exam.interactions[q.id] = appState.interaction;
    }
  }

  function openHome() {
    stopExamTimer();
    appState.view = 'home';
    appState.activeModuleId = null;
    updateSidebarStats();
    renderStage();
  }

  function openModule(modId, mode = 'lesson', pageIdx = 0) {
    stopExamTimer();
    const mod = window.PE_MODULES.find(m => m.id === modId);
    if (!mod) return;
    appState.view = 'module';
    appState.activeModuleId = modId;
    appState.chapterMode = mode;
    appState.lessonPageIdx = pageIdx;
    appState.queue = applyFilters(mod.questions.map(q => ({ ...q, moduleId: mod.id, moduleTitle: mod.title })));
    appState.qIndex = 0;
    resetInteractionForCurrent();
    updateSidebarStats();
    renderStage();
    window.scrollTo({ top: 0, behavior: 'smooth' });
  }

  function openAuditDrill() {
    stopExamTimer();
    appState.view = 'audit';
    appState.activeModuleId = null;
    const pool = allQuestions().filter(q => q.type === 'code-audit' || (q.tags || []).includes('AI-Trap'));
    appState.queue = applyFilters(pool);
    appState.qIndex = 0;
    resetInteractionForCurrent();
    updateSidebarStats();
    renderStage();
  }

  function openExamMissedQueue() {
    stopExamTimer();
    const examMissed = appState.exam
      ? appState.queue.filter(q => appState.exam.results[q.id] !== true)
      : [];
    const searchEl = document.getElementById('searchInput');
    const apiEl = document.getElementById('apiFilter');
    const diffEl = document.getElementById('diffFilter');
    const typeEl = document.getElementById('typeFilter');
    if (searchEl) searchEl.value = '';
    if (apiEl) apiEl.value = 'all';
    if (diffEl) diffEl.value = 'all';
    if (typeEl) typeEl.value = 'all';
    appState.view = 'missed';
    appState.activeModuleId = null;
    appState.examMissedPool = examMissed;
    appState.queue = [...examMissed];
    appState.qIndex = 0;
    resetInteractionForCurrent();
    updateSidebarStats();
    renderStage();
  }

  function openMissedQueue() {
    stopExamTimer();
    appState.view = 'missed';
    appState.activeModuleId = null;
    appState.examMissedPool = null;
    const pool = allQuestions().filter(q => {
      const p = appState.progress[q.id];
      return p && (p.status === 'wrong' || p.rusty);
    });
    appState.queue = applyFilters(pool);
    appState.qIndex = 0;
    resetInteractionForCurrent();
    updateSidebarStats();
    renderStage();
  }

  function openLabs(labId) {
    stopExamTimer();
    appState.view = 'labs';
    appState.activeModuleId = null;
    if (labId) window.PE_VISUAL_LABS.openLab(labId);
    updateSidebarStats();
    renderStage();
  }

  function openPeLabs() {
    stopExamTimer();
    appState.view = 'pelabs';
    appState.activeModuleId = null;
    updateSidebarStats();
    renderStage();
  }

  function findLiveLabById(id) {
    if (!id || !window.PE_LIVE_LABS) return null;
    return window.PE_LIVE_LABS.scenes.find(x => x.id === id) ||
           window.PE_LIVE_LABS.cppLabs.find(x => x.id === id) || null;
  }

  function renderVsCodeLinks(refs) {
    if (!refs || !refs.length) return '';
    return `
      <div class="vscode-link-list">
        ${refs.map(r => {
          const url = window.PE_VSCODE_URL(r.file, r.line);
          return `
            <a class="vscode-link" href="${url}" title="Open directly in VS Code">
              <span><strong>${esc(r.symbol)}</strong> — ${esc(r.file)}${r.line ? ':' + r.line : ''}</span>
              <span class="vscode-badge">Open in VS Code ↗</span>
            </a>
          `;
        }).join('')}
      </div>
    `;
  }

  function renderCmdBox(label, cmd) {
    return `
      <div style="font-size:11.5px;color:var(--text-muted);margin-top:6px;font-weight:600">${esc(label)}</div>
      <div class="cmd-box">
        <code>${esc(cmd)}</code>
        <button class="copy-btn" data-copy-cmd="${esc(cmd)}">Copy</button>
      </div>
    `;
  }

  function renderPeLabsView(stage) {
    const labs = window.PE_LIVE_LABS;
    stage.innerHTML = `
      <div class="hero">
        <h1>Live Runnable PhasmaEngine Labs (Scenes &amp; C++ RHI Faults)</h1>
        <p>
          Every lab ships a <strong>working (OK)</strong> and <strong>deliberately broken (FAULT)</strong> version you can launch on Vulkan or DX12 and inspect in PE's viewport, <code>PhasmaEngine.log</code>, Vulkan Validation, DX12 Debug Layer, RenderDoc, or PIX.
        </p>
        ${renderCmdBox('One-time build for the opt-in C++ RHI Fault Lab (default OFF in normal PE builds):', 'cmake -B build-ninja -DPE_BUILD_RHI_REFRESHER_LAB=ON && cmake --build build-ninja --config Release --target PhasmaRhiRefresherLab')}
      </div>

      <div class="section-title">
        <span>Runnable PE Scenes + Lua Pipeline Scripts + Shaders (Zero C++ Rebuild)</span>
        <span class="pill cyan">${labs.scenes.length} Pairs</span>
      </div>
      <div class="live-lab-grid">
        ${labs.scenes.map(s => `
          <div class="live-lab-card">
            <div class="q-badges"><span class="pill emerald">${esc(s.category)}</span></div>
            <h3>${esc(s.title)}</h3>
            <p>${formatInlineCode(s.what)}</p>
            ${renderCmdBox('Run OK Scene:', s.okCmd)}
            ${renderCmdBox('Run FAULT Scene:', s.faultCmd)}
            <div class="lab-callout" style="font-size:12.5px"><strong>What to inspect:</strong> ${formatInlineCode(s.observe)}</div>
            ${renderVsCodeLinks([
              { file: s.okFile, symbol: 'OK File', line: 1 },
              { file: s.faultFile, symbol: 'FAULT File', line: 1 },
              ...(s.refs || [])
            ])}
          </div>
        `).join('')}
      </div>

      <div class="section-title">
        <span>Isolated C++ RHI Fault Labs (PhasmaRhiRefresherLab — Vulkan &amp; DX12)</span>
        <span class="pill amber">${labs.cppLabs.length} Labs</span>
      </div>
      <div class="live-lab-grid">
        ${labs.cppLabs.map(c => `
          <div class="live-lab-card">
            <div class="q-badges"><span class="pill amber">C++ RHI Lab</span><span class="tag">--lab ${esc(c.labArg)}</span></div>
            <h3>${esc(c.title)}</h3>
            <p>${formatInlineCode(c.what)}</p>
            ${renderCmdBox('Run OK Mode:', c.okCmd)}
            ${renderCmdBox('Run FAULT Mode:', c.faultCmd)}
            <div class="lab-callout" style="font-size:12.5px"><strong>What to inspect:</strong> ${formatInlineCode(c.observe)}</div>
            ${renderVsCodeLinks(c.refs || [])}
          </div>
        `).join('')}
      </div>
    `;
  }

  function startExam() {
    stopExamTimer();
    const pool = [...allQuestions()];
    for (let i = pool.length - 1; i > 0; i--) {
      const j = Math.floor(Math.random() * (i + 1));
      [pool[i], pool[j]] = [pool[j], pool[i]];
    }
    appState.view = 'exam';
    appState.activeModuleId = null;
    appState.queue = pool.slice(0, Math.min(25, pool.length));
    appState.qIndex = 0;
    const examDurationSec = 25 * 60;
    appState.exam = {
      active: true,
      deadlineMs: Date.now() + examDurationSec * 1000,
      secondsLeft: examDurationSec,
      results: {},
      interactions: {},
      finished: false,
      timerId: setInterval(() => {
        if (!appState.exam || appState.exam.finished) return;
        appState.exam.secondsLeft = Math.max(0, Math.ceil((appState.exam.deadlineMs - Date.now()) / 1000));
        const el = document.getElementById('examTimerDisplay');
        if (el) el.textContent = formatTime(appState.exam.secondsLeft);
        if (appState.exam.secondsLeft <= 0) {
          finishExam();
        }
      }, 1000)
    };
    resetInteractionForCurrent();
    updateSidebarStats();
    renderStage();
  }

  function finishExam() {
    stopExamTimer();
    if (appState.exam && !appState.exam.finished) {
      appState.exam.finished = true;
      for (const q of appState.queue) {
        if (appState.exam.results[q.id] !== true) {
          appState.exam.results[q.id] = false;
          const prev = appState.progress[q.id] || { attempts: 0, rusty: false };
          appState.progress[q.id] = {
            status: 'wrong',
            rusty: true,
            attempts: prev.attempts
          };
        }
      }
      saveProgress();
    }
    renderStage();
  }

  function formatTime(sec) {
    const s = Math.max(0, sec);
    const m = Math.floor(s / 60);
    const r = s % 60;
    return `${String(m).padStart(2, '0')}:${String(r).padStart(2, '0')}`;
  }

  function openSearchResults() {
    if (isExamActive()) return; // keep active timed exam uninterrupted until finished or explicitly exited
    const f = getFilters();
    if (!f.search && f.api === 'all' && f.diff === 'all' && f.type === 'all') {
      if (appState.view === 'search') openHome();
      else if (appState.view === 'module') openModule(appState.activeModuleId, appState.chapterMode, appState.lessonPageIdx);
      else if (appState.view === 'audit') openAuditDrill();
      else if (appState.view === 'missed') {
        if (appState.examMissedPool) {
          appState.queue = [...appState.examMissedPool];
          appState.qIndex = 0;
          resetInteractionForCurrent();
          updateSidebarStats();
          renderStage();
        } else {
          openMissedQueue();
        }
      }
      return;
    }
    stopExamTimer();
    if (appState.view === 'module' && appState.activeModuleId) {
      openModule(appState.activeModuleId, 'quiz', 0);
      return;
    }
    if (appState.view === 'audit') {
      openAuditDrill();
      return;
    }
    if (appState.view === 'missed') {
      if (appState.examMissedPool) {
        appState.queue = applyFilters(appState.examMissedPool);
        appState.qIndex = 0;
        resetInteractionForCurrent();
        updateSidebarStats();
        renderStage();
      } else {
        openMissedQueue();
      }
      return;
    }
    appState.view = 'search';
    appState.queue = applyFilters(allQuestions());
    appState.qIndex = 0;
    resetInteractionForCurrent();
    updateSidebarStats();
    renderStage();
  }

  function renderChapterBar(mod) {
    const idx = window.PE_MODULES.findIndex(m => m.id === mod.id);
    const lesson = window.PE_LESSONS?.[mod.id];
    const pageCount = lesson?.pages?.length || 0;
    const isLesson = appState.chapterMode === 'lesson';
    return `
      <div class="chapter-bar">
        <div>
          <div class="module-num">CHAPTER 0${idx + 1}</div>
          <strong style="font-size:18px;color:#fff">${esc(mod.title)}</strong>
        </div>
        <div class="chapter-mode-switch">
          <button class="chapter-mode-btn ${isLesson ? 'active' : ''}" data-chap-mode="lesson">📖 Study Guide (${pageCount} pages)</button>
          <button class="chapter-mode-btn ${!isLesson ? 'active' : ''}" data-chap-mode="quiz">🧪 Chapter Quiz (${mod.questions.length} Qs)</button>
        </div>
      </div>
    `;
  }

  function renderLessonReader(stage, mod) {
    const lesson = window.PE_LESSONS?.[mod.id];
    if (!lesson || !lesson.pages || !lesson.pages.length) {
      appState.chapterMode = 'quiz';
      renderQuestionRunner(stage);
      return;
    }

    const pIdx = Math.max(0, Math.min(appState.lessonPageIdx, lesson.pages.length - 1));
    const page = lesson.pages[pIdx];
    const isLastPage = pIdx === lesson.pages.length - 1;
    const isRead = !!appState.readPages[`${mod.id}:${pIdx}`];

    const liveLabObjs = (lesson.liveLabs || []).map(findLiveLabById).filter(Boolean);

    stage.innerHTML = `
      ${renderChapterBar(mod)}

      <div class="lesson-page-pills">
        ${lesson.pages.map((p, i) => {
          const done = !!appState.readPages[`${mod.id}:${i}`];
          return `<button class="page-pill ${i === pIdx ? 'active' : (done ? 'read' : '')}" data-lesson-page="${i}">${done ? '✓ ' : ''}Page ${i + 1}: ${esc(p.title.replace(/^Page \d+\s*[—-]\s*/, ''))}</button>`;
        }).join('')}
      </div>

      <article class="lesson-shell">
        <div class="lesson-head">
          <div class="q-badges">
            <span class="pill cyan">PAGE ${pIdx + 1} OF ${lesson.pages.length}</span>
            ${isRead ? '<span class="pill emerald">✓ READ</span>' : ''}
            ${(mod.focusTags || []).map(t => `<span class="tag">${esc(t)}</span>`).join('')}
          </div>
          <h1>${esc(page.title)}</h1>
          <p class="lesson-sub">${esc(page.subtitle || lesson.intro)}</p>
        </div>

        ${pIdx === 0 ? `<div class="lesson-prose" style="color:#cbd5e1">${formatInlineCode(lesson.intro)}</div>` : ''}

        ${page.image ? `
          <div class="q-image-box" data-zoom-src="${page.image}" data-zoom-cap="${esc(page.imageCaption || page.title)}">
            <img src="${page.image}" alt="${esc(page.title)}" style="max-height:440px" />
            ${page.imageCaption ? `<div class="q-image-caption">${esc(page.imageCaption)} (click to zoom)</div>` : ''}
          </div>
        ` : ''}

        ${page.why ? `
          <div class="why-box">
            <strong>Why This Exists (Hardware &amp; Engineering Mental Model)</strong>
            ${formatInlineCode(page.why)}
          </div>
        ` : ''}

        ${(page.sections || []).map(sec => `
          <section class="lesson-section">
            <h2>${formatInlineCode(sec.heading)}</h2>
            ${sec.prose ? `<p class="lesson-prose">${formatInlineCode(sec.prose)}</p>` : ''}
            ${sec.bullets && sec.bullets.length ? `
              <ul class="lesson-bullets">
                ${sec.bullets.map(b => `<li>${formatInlineCode(b)}</li>`).join('')}
              </ul>
            ` : ''}
            ${sec.compareTable ? `
              <div class="compare-wrap">
                <table class="compare-table">
                  <thead><tr>${sec.compareTable.headers.map(h => `<th>${formatInlineCode(h)}</th>`).join('')}</tr></thead>
                  <tbody>
                    ${sec.compareTable.rows.map(row => `<tr>${row.map(cell => `<td>${formatInlineCode(cell)}</td>`).join('')}</tr>`).join('')}
                  </tbody>
                </table>
              </div>
            ` : ''}
            ${sec.pseudocode ? `
              <div class="code-label">Mental Model (Pseudocode)</div>
              <pre class="q-code" style="margin:0">${esc(sec.pseudocode)}</pre>
            ` : ''}
            ${sec.realCode ? `
              <div class="code-label">Real PhasmaEngine Source</div>
              <pre class="q-code" style="margin:0">${esc(sec.realCode)}</pre>
            ` : ''}
            ${sec.warning ? `<div class="ai-trap-box"><strong>⚠ Watch Out / AI-Code Red Flag:</strong> ${formatInlineCode(sec.warning)}</div>` : ''}
            ${sec.refs && sec.refs.length ? renderVsCodeLinks(sec.refs) : ''}
          </section>
        `).join('')}

        ${isLastPage && (lesson.labId || liveLabObjs.length) ? `
          <section class="lesson-section">
            <h2>Try It Live in PhasmaEngine</h2>
            <p class="lesson-prose">Before taking the chapter quiz, play with the matching interactive simulator or run the real OK vs FAULT lab on Vulkan &amp; DX12:</p>
            <div style="display:flex;gap:10px;flex-wrap:wrap;margin-bottom:4px">
              ${lesson.labId ? `<button class="btn emerald" data-jump-lab="${lesson.labId}">Open Interactive Visual Simulator →</button>` : ''}
              ${liveLabObjs.length ? `<button class="btn" id="lessonOpenAllPeLabs">Open All Live PE Labs →</button>` : ''}
            </div>
            ${liveLabObjs.slice(0, 2).map(l => `
              <div class="lab-callout" style="margin-top:4px">
                <strong>${esc(l.title)}</strong><br/>
                <span style="color:var(--text-muted);font-size:12.8px">${formatInlineCode(l.observe)}</span>
                ${renderCmdBox('OK:', l.okCmd)}
                ${renderCmdBox('FAULT:', l.faultCmd)}
              </div>
            `).join('')}
          </section>
        ` : ''}

        <div class="lesson-footer-nav">
          <div style="display:flex;gap:8px;flex-wrap:wrap">
            <button class="btn" id="lessonPrevBtn" ${pIdx === 0 ? 'disabled' : ''}>← Previous Page</button>
            <button class="btn small ${isRead ? 'emerald' : ''}" id="markReadBtn">${isRead ? '✓ Page Marked Read' : 'Mark Page Read'}</button>
          </div>
          <div style="display:flex;gap:8px;flex-wrap:wrap">
            ${!isLastPage
              ? `<button class="btn primary" id="lessonNextBtn">Next Page (${pIdx + 2} / ${lesson.pages.length}) →</button>`
              : `<button class="btn primary" id="startChapterQuizBtn">Finished Reading — Start Chapter Quiz (${mod.questions.length} Qs) →</button>`
            }
          </div>
        </div>
      </article>
    `;

    // Bind chapter controls
    stage.querySelectorAll('[data-chap-mode]').forEach(btn => {
      btn.addEventListener('click', () => {
        appState.chapterMode = btn.dataset.chapMode;
        renderStage();
      });
    });
    stage.querySelectorAll('[data-lesson-page]').forEach(btn => {
      btn.addEventListener('click', () => {
        appState.lessonPageIdx = Number(btn.dataset.lessonPage);
        renderStage();
        window.scrollTo({ top: 0, behavior: 'smooth' });
      });
    });
    stage.querySelectorAll('[data-jump-lab]').forEach(btn => {
      btn.addEventListener('click', () => openLabs(btn.dataset.jumpLab));
    });
    const openPeLabsBtn = document.getElementById('lessonOpenAllPeLabs');
    if (openPeLabsBtn) openPeLabsBtn.addEventListener('click', openPeLabs);

    const prevBtn = document.getElementById('lessonPrevBtn');
    if (prevBtn) prevBtn.addEventListener('click', () => {
      if (pIdx > 0) {
        appState.lessonPageIdx = pIdx - 1;
        renderStage();
        window.scrollTo({ top: 0, behavior: 'smooth' });
      }
    });
    const markBtn = document.getElementById('markReadBtn');
    if (markBtn) markBtn.addEventListener('click', () => {
      markPageRead(mod.id, pIdx);
      renderStage();
    });
    const nextBtn = document.getElementById('lessonNextBtn');
    if (nextBtn) nextBtn.addEventListener('click', () => {
      markPageRead(mod.id, pIdx);
      appState.lessonPageIdx = pIdx + 1;
      renderStage();
      window.scrollTo({ top: 0, behavior: 'smooth' });
    });
    const quizBtn = document.getElementById('startChapterQuizBtn');
    if (quizBtn) quizBtn.addEventListener('click', () => {
      markPageRead(mod.id, pIdx);
      appState.chapterMode = 'quiz';
      renderStage();
      window.scrollTo({ top: 0, behavior: 'smooth' });
    });
  }

  // ---------- RENDERING VIEWS ----------
  function renderHome(stage) {
    const qs = allQuestions();
    const totalPages = window.PE_MODULES.reduce((acc, m) => acc + (window.PE_LESSONS?.[m.id]?.pages?.length || 0), 0);
    const gallery = [
      {
        src: 'assets/rhi-bridge-cutaway.png',
        title: 'PhasmaEngine RHI Bridge (Ch 1 & 2)',
        desc: 'One unified RHI surface dispatching to Vulkan (SPIR-V + VMA + Sync2), DX12 (DXIL + D3D12MA + RootSig), and WebGPU.'
      },
      {
        src: 'assets/command-queue-conveyor.png',
        title: 'Per-Thread Command Pools & GPU Queue (Ch 3)',
        desc: 'Isolated CPU thread pools feeding Queue::Submit (Mutex + Timeline N++) and GPU Indirect Draws.'
      },
      {
        src: 'assets/barrier-hazards.png',
        title: 'GPU Artifact & Hazard Field Guide (Ch 4)',
        desc: 'Recognize missing UAV barriers, shadow RAW races, stale Hi-Z occlusion, and missing sRGB decode on sight.'
      },
      {
        src: 'assets/memory-lanes.png',
        title: 'CPU RAM → PCIe → ReBAR → GPU VRAM (Ch 5)',
        desc: 'Hardware data lanes behind VMA & D3D12MA heaps (UPLOAD vs GPU_UPLOAD vs DEFAULT).'
      },
      {
        src: 'assets/shader-binding-desk.png',
        title: 'Shader Compiler Prism & 3 Binding Tiers (Ch 6)',
        desc: 'HLSL/Slang → SPIR-V/DXIL/WGSL + 128 B Push Constants, Spaces 0..3 Tables, and space 100 Bindless Wall.'
      },
      {
        src: 'assets/frame-pipeline-strip.png',
        title: '5-Stage PE Frame Breakdown (Ch 7)',
        desc: 'Reversed-Z Depth → G-Buffer → Forward+ 16×16 Light Tiles → Lighting/GI → Tonemapped Beauty.'
      },
      {
        src: 'assets/depth-equal-speckle.png',
        title: 'Real PE Bug: DX12 Depth EQUAL Speckling (Ch 7)',
        desc: 'Why p*(J*(M*VP)) vs p*((J*M)*VP) without precise broke skinned meshes in GBufferVS.'
      }
    ];

    stage.innerHTML = `
      <div class="hero">
        <h1>Learn PhasmaEngine: Rendering, RHI &amp; C++ Handbook</h1>
        <p>
          <strong>Read first, test second.</strong> Walk through <strong>${totalPages} illustrated study pages across ${window.PE_MODULES.length} chapters</strong> explaining <em>why</em> every RHI abstraction, Vulkan/DX12/WebGPU call, barrier, memory heap, and render pass works — complete with pseudocode, real PE C++/HLSL excerpts, <code>vscode://</code> links, <strong>5 interactive simulators</strong>, <strong>10 runnable OK-vs-FAULT PE labs</strong>, and <strong>${qs.length} mastery check questions</strong> after each chapter.
        </p>
        <div class="hero-actions">
          <button class="btn primary" id="heroStartM1">📖 Start Reading: Chapter 1 — RHI &amp; C++</button>
          <button class="btn emerald" id="heroLabsBtn">Open Interactive Simulators</button>
          <button class="btn" id="heroPeLabsBtn">Run Live PE Scenes &amp; C++ Labs</button>
          <button class="btn amber" id="heroAuditBtn">AI-Code Audit Drill</button>
        </div>
      </div>

      <div class="section-title">
        <span>Handbook Chapters — Learn First, Quiz After Each Chapter</span>
        <span style="font-size:12px;color:var(--text-muted);font-weight:400">${window.PE_MODULES.length} chapters · ${totalPages} guide pages · ${qs.length} quiz questions</span>
      </div>
      <div class="module-grid">
        ${window.PE_MODULES.map((m, idx) => {
          const done = m.questions.filter(q => appState.progress[q.id]?.status === 'correct').length;
          const rd = countModuleReadPages(m.id);
          const denom = m.questions.length + rd.total;
          const pct = denom ? Math.round(((done + rd.read) / denom) * 100) : 0;
          return `
            <div class="module-card" data-open-mod="${m.id}">
              <div class="module-card-head">
                <div>
                  <div class="module-num">CHAPTER 0${idx + 1} · ${rd.total} STUDY PAGES · ${m.questions.length} QUIZ Qs</div>
                  <h3>${esc(m.title)}</h3>
                </div>
                <span class="pill ${pct === 100 ? 'emerald' : 'cyan'}">${pct}%</span>
              </div>
              <p>${esc(m.summary)}</p>
              <div class="mini-bar"><div class="mini-bar-fill" style="width:${pct}%"></div></div>
              <div class="module-tags">
                ${(m.focusTags || []).map(t => `<span class="tag">${esc(t)}</span>`).join('')}
              </div>
              <div class="module-card-actions">
                <button class="btn small primary" data-read-mod="${m.id}">📖 Read Guide (${rd.read}/${rd.total})</button>
                <button class="btn small" data-quiz-mod="${m.id}">🧪 Quiz (${done}/${m.questions.length})</button>
              </div>
            </div>
          `;
        }).join('')}
      </div>

      <div class="section-title">
        <span>Visual Illustrations &amp; Hardware Cutaway Gallery (Zero UML)</span>
        <span style="font-size:12px;color:var(--text-muted);font-weight:400">Click any illustration to zoom full-screen</span>
      </div>
      <div class="gallery-grid">
        ${gallery.map(g => `
          <div class="gallery-card" data-zoom-src="${g.src}" data-zoom-cap="${esc(g.title + ' — ' + g.desc)}">
            <img src="${g.src}" alt="${esc(g.title)}" />
            <div class="gallery-meta">
              <strong>${esc(g.title)}</strong>
              <span>${esc(g.desc)}</span>
            </div>
          </div>
        `).join('')}
      </div>
    `;

    document.getElementById('heroStartM1').addEventListener('click', () => openModule(window.PE_MODULES[0].id, 'lesson', 0));
    document.getElementById('heroAuditBtn').addEventListener('click', openAuditDrill);
    document.getElementById('heroLabsBtn').addEventListener('click', () => openLabs('swimlane'));
    document.getElementById('heroPeLabsBtn').addEventListener('click', openPeLabs);
    stage.querySelectorAll('[data-read-mod]').forEach(btn => {
      btn.addEventListener('click', e => { e.stopPropagation(); openModule(btn.dataset.readMod, 'lesson', 0); });
    });
    stage.querySelectorAll('[data-quiz-mod]').forEach(btn => {
      btn.addEventListener('click', e => { e.stopPropagation(); openModule(btn.dataset.quizMod, 'quiz', 0); });
    });
    stage.querySelectorAll('[data-open-mod]').forEach(el => {
      el.addEventListener('click', () => openModule(el.dataset.openMod, 'lesson', 0));
    });
  }

  function renderExamSummary(stage) {
    const total = appState.queue.length;
    const res = appState.exam.results;
    const correctCount = Object.values(res).filter(Boolean).length;
    const pct = total ? Math.round((correctCount / total) * 100) : 0;

    const byMod = {};
    for (const q of appState.queue) {
      if (!byMod[q.moduleTitle]) byMod[q.moduleTitle] = { ok: 0, total: 0 };
      byMod[q.moduleTitle].total++;
      if (res[q.id]) byMod[q.moduleTitle].ok++;
    }

    stage.innerHTML = `
      <div class="q-card">
        <div class="q-badges"><span class="pill cyan">EXAM COMPLETE</span></div>
        <h2 style="margin:0 0 8px;font-size:24px;color:#fff">Score: ${correctCount} / ${total} (${pct}%)</h2>
        <p style="color:var(--text-muted);margin:0 0 18px">Every missed question has been added to your <strong>Missed / Rusty Queue</strong> for targeted review.</p>
        <div style="display:grid;grid-template-columns:repeat(auto-fit,minmax(240px,1fr));gap:10px;margin-bottom:20px">
          ${Object.entries(byMod).map(([title, s]) => {
            const mp = Math.round((s.ok / s.total) * 100);
            return `
              <div class="lab-callout">
                <strong>${esc(title)}</strong><br/>
                <span style="font-family:var(--mono);color:${mp >= 80 ? '#34d399' : mp >= 50 ? '#fbbf24' : '#f87171'}">${s.ok} / ${s.total} (${mp}%)</span>
              </div>
            `;
          }).join('')}
        </div>
        <div class="hero-actions">
          <button class="btn primary" id="retryMissedBtn" ${total - correctCount === 0 ? 'disabled' : ''}>Review Missed Questions (${total - correctCount})</button>
          <button class="btn" id="newExamBtn">Start Fresh Exam</button>
          <button class="btn" id="backHomeBtn">Back to Overview</button>
        </div>
      </div>
    `;
    document.getElementById('retryMissedBtn').addEventListener('click', openExamMissedQueue);
    document.getElementById('newExamBtn').addEventListener('click', startExam);
    document.getElementById('backHomeBtn').addEventListener('click', openHome);
  }

  function renderQuestionRunner(stage) {
    if (appState.view === 'exam' && appState.exam?.finished) {
      renderExamSummary(stage);
      return;
    }

    if (!appState.queue.length) {
      stage.innerHTML = `
        <div class="empty-state">
          <h3 style="color:#fff;margin:0 0 8px">No questions match this view or filter</h3>
          <p>Try clearing your search box or setting API/Difficulty/Type filters back to All.</p>
          <button class="btn primary" id="clearFiltersBtn">Reset Filters &amp; Return Home</button>
        </div>
      `;
      document.getElementById('clearFiltersBtn').addEventListener('click', () => {
        document.getElementById('searchInput').value = '';
        document.getElementById('apiFilter').value = 'all';
        document.getElementById('diffFilter').value = 'all';
        document.getElementById('typeFilter').value = 'all';
        openHome();
      });
      return;
    }

    const q = appState.queue[appState.qIndex];
    const inter = appState.interaction;
    const saved = appState.progress[q.id];

    const typeLabels = {
      'mcq': 'Scenario MCQ',
      'code-audit': 'Spot-the-Bug AI Code Audit',
      'api-match': 'Cross-API Translation Match',
      'order': 'Sequence Ordering',
      'multi-select': 'Multi-Check Audit'
    };
    const diffColors = { core: 'emerald', deep: 'cyan', boss: 'violet' };

    let headerTitle = q.moduleTitle;
    if (appState.view === 'audit') headerTitle = 'AI-Code Audit Drill';
    else if (appState.view === 'missed') headerTitle = 'Missed / Rusty Review Queue';
    else if (appState.view === 'exam') headerTitle = 'Timed Exam Mode';
    else if (appState.view === 'search') headerTitle = 'Filtered Search Results';

    let bodyHtml = '';

    // 1. MCQ
    if (q.type === 'mcq') {
      const order = inter.optionOrder || q.options.map((_, i) => i);
      bodyHtml = `
        ${q.code ? `<pre class="q-code">${esc(q.code)}</pre>` : ''}
        <div class="options-list">
          ${order.map((origIdx, dispIdx) => {
            const opt = q.options[origIdx];
            let cls = '';
            if (inter.submitted) {
              if (origIdx === q.answer) cls = 'correct';
              else if (origIdx === inter.picked) cls = 'wrong';
            } else if (origIdx === inter.picked) {
              cls = 'selected';
            }
            return `
              <button class="option-btn ${cls}" data-mcq-idx="${origIdx}" ${inter.submitted ? 'disabled' : ''}>
                <span class="option-key">${dispIdx + 1}</span>
                <span class="option-text">${formatInlineCode(opt)}</span>
              </button>
            `;
          }).join('')}
        </div>
      `;
    }

    // 2. MULTI-SELECT
    else if (q.type === 'multi-select') {
      const order = inter.optionOrder || q.options.map((_, i) => i);
      bodyHtml = `
        ${q.code ? `<pre class="q-code">${esc(q.code)}</pre>` : ''}
        <div style="font-size:12.5px;color:var(--amber);margin-bottom:10px">Select ALL statements that are true, then click Check Answer.</div>
        <div class="options-list">
          ${order.map(origIdx => {
            const opt = q.options[origIdx];
            const isSel = inter.selected.has(origIdx);
            const isAns = q.answers.includes(origIdx);
            let cls = '';
            if (inter.submitted) {
              if (isAns) cls = 'correct';
              else if (isSel && !isAns) cls = 'wrong';
            } else if (isSel) {
              cls = 'selected';
            }
            return `
              <button class="option-btn ${cls}" data-multi-idx="${origIdx}" ${inter.submitted ? 'disabled' : ''}>
                <span class="option-key">${isSel ? '✓' : '☐'}</span>
                <span class="option-text">${formatInlineCode(opt)}</span>
              </button>
            `;
          }).join('')}
        </div>
      `;
    }

    // 3. CODE-AUDIT (click buggy line(s) + pick root cause)
    else if (q.type === 'code-audit') {
      const order = inter.optionOrder || q.options.map((_, i) => i);
      bodyHtml = `
        <div style="font-size:12.5px;color:var(--amber);margin-bottom:8px">
          Step 1: Click the buggy line(s) in the snippet below (${q.bugLines.length} line${q.bugLines.length > 1 ? 's' : ''} to catch).
          Step 2: Pick the exact root cause.
        </div>
        <div class="audit-code-box">
          ${q.codeLines.map((line, i) => {
            const lnum = i + 1;
            const picked = inter.pickedLines.has(lnum);
            const isBug = q.bugLines.includes(lnum);
            let cls = '';
            if (inter.submitted) {
              if (isBug && picked) cls = 'bug-actual';
              else if (isBug && !picked) cls = 'bug-missed';
              else if (!isBug && picked) cls = 'bug-missed';
            } else if (picked) {
              cls = 'picked';
            }
            return `
              <button type="button" class="audit-line ${cls}" data-audit-line="${lnum}" aria-pressed="${picked ? 'true' : 'false'}" ${inter.submitted ? 'disabled' : ''}>
                <span class="audit-lnum">${lnum}</span>
                <span class="audit-ltext">${esc(line)}</span>
              </button>
            `;
          }).join('')}
        </div>
        <div class="options-list">
          ${order.map((origIdx, dispIdx) => {
            const opt = q.options[origIdx];
            let cls = '';
            if (inter.submitted) {
              if (origIdx === q.answer) cls = 'correct';
              else if (origIdx === inter.pickedReason) cls = 'wrong';
            } else if (origIdx === inter.pickedReason) {
              cls = 'selected';
            }
            return `
              <button class="option-btn ${cls}" data-audit-reason="${origIdx}" ${inter.submitted ? 'disabled' : ''}>
                <span class="option-key">${String.fromCharCode(65 + dispIdx)}</span>
                <span class="option-text">${formatInlineCode(opt)}</span>
              </button>
            `;
          }).join('')}
        </div>
      `;
    }

    // 4. API-MATCH
    else if (q.type === 'api-match') {
      const letters = ['A', 'B', 'C', 'D', 'E', 'F'];
      bodyHtml = `
        <div style="font-size:12.5px;color:var(--cyan);margin-bottom:10px">
          Select an item on the Left, then select its matching equivalent on the Right to pair them.
        </div>
        <div class="match-grid">
          <div class="match-col">
            <div class="match-col-head">${esc(q.leftLabel || 'PhasmaEngine / Concept')}</div>
            ${q.pairs.map((p, lIdx) => {
              const rOrig = inter.pairings[lIdx];
              let cls = '';
              if (inter.submitted) {
                cls = rOrig === lIdx ? 'correct' : 'wrong';
              } else if (inter.activeLeft === lIdx) {
                cls = 'active-left';
              } else if (rOrig !== undefined) {
                cls = 'paired';
              }
              return `
                <button type="button" class="match-item ${cls}" data-match-left="${lIdx}" aria-pressed="${inter.activeLeft === lIdx ? 'true' : 'false'}" ${inter.submitted ? 'disabled' : ''}>
                  <span>${formatInlineCode(p.left)}</span>
                  <span class="pair-badge">${letters[lIdx]}</span>
                </button>
              `;
            }).join('')}
          </div>
          <div class="match-col">
            <div class="match-col-head">${esc(q.rightLabel || 'API Call / Hardware Rule')}</div>
            ${inter.rightShuffled.map(rObj => {
              const pairedLeft = Object.keys(inter.pairings).find(k => inter.pairings[k] === rObj.origIdx);
              let cls = '';
              if (inter.submitted) {
                cls = Number(pairedLeft) === rObj.origIdx ? 'correct' : 'wrong';
              } else if (pairedLeft !== undefined) {
                cls = 'paired';
              }
              return `
                <button type="button" class="match-item ${cls}" data-match-right="${rObj.origIdx}" aria-pressed="${pairedLeft !== undefined ? 'true' : 'false'}" ${inter.submitted ? 'disabled' : ''}>
                  <span>${formatInlineCode(rObj.text)}</span>
                  ${pairedLeft !== undefined ? `<span class="pair-badge">${letters[Number(pairedLeft)]}</span>` : ''}
                </button>
              `;
            }).join('')}
          </div>
        </div>
      `;
    }

    // 5. ORDER
    else if (q.type === 'order') {
      bodyHtml = `
        <div style="font-size:12.5px;color:var(--cyan);margin-bottom:10px">
          Use ↑ / ↓ to arrange these steps in exact execution order (top = first).
        </div>
        <div class="order-list">
          ${inter.orderItems.map((it, idx) => {
            let cls = '';
            if (inter.submitted) cls = it.origIdx === idx ? 'correct' : 'wrong';
            return `
              <div class="order-row ${cls}">
                <span class="order-idx">${idx + 1}</span>
                <span class="order-label">${formatInlineCode(it.text)}</span>
                <div class="order-arrows">
                  <button class="arrow-btn" data-ord-up="${idx}" ${inter.submitted || idx === 0 ? 'disabled' : ''}>↑</button>
                  <button class="arrow-btn" data-ord-down="${idx}" ${inter.submitted || idx === inter.orderItems.length - 1 ? 'disabled' : ''}>↓</button>
                </div>
              </div>
            `;
          }).join('')}
        </div>
      `;
    }

    const canSubmit = !inter.submitted && (
      (q.type === 'mcq' && inter.picked !== null) ||
      (q.type === 'multi-select' && inter.selected.size > 0) ||
      (q.type === 'code-audit' && inter.pickedLines.size > 0 && inter.pickedReason !== null) ||
      (q.type === 'api-match' && Object.keys(inter.pairings).length === q.pairs.length) ||
      (q.type === 'order')
    );

    const liveLabObj = findLiveLabById(q.liveLab);
    const activeExpTab = inter.expTab || 'mental';
    const explainHtml = inter.submitted ? `
      <div class="explain-box">
        <div class="explain-verdict ${inter.isCorrect ? 'ok' : 'bad'}">
          ${inter.isCorrect ? '✓ Solid! You nailed it.' : '✕ Catch this gap — review the breakdown below.'}
        </div>
        ${q.type === 'order' && !inter.isCorrect ? `
          <div style="font-size:12.5px;color:#cbd5e1">
            <strong>Exact Order:</strong> ${q.items.map((x, i) => `${i + 1}) ${formatInlineCode(x)}`).join(' → ')}
          </div>
        ` : ''}
        ${q.type === 'api-match' && !inter.isCorrect ? `
          <div style="font-size:12.5px;color:#cbd5e1">
            <strong>Exact Pairs:</strong><br/>
            ${q.pairs.map(p => `• ${formatInlineCode(p.left)} ↔ ${formatInlineCode(p.right)}`).join('<br/>')}
          </div>
        ` : ''}

        <div class="exp-tabs">
          <button class="exp-tab ${activeExpTab === 'mental' ? 'active' : ''}" data-exp-tab="mental">Mental Model &amp; Pseudocode</button>
          ${q.realCode ? `<button class="exp-tab ${activeExpTab === 'real' ? 'active' : ''}" data-exp-tab="real">Real PE Code</button>` : ''}
          ${(q.refs && q.refs.length) || q.peSource ? `<button class="exp-tab ${activeExpTab === 'refs' ? 'active' : ''}" data-exp-tab="refs">PE Source (VS Code)</button>` : ''}
          ${liveLabObj ? `<button class="exp-tab ${activeExpTab === 'live' ? 'active' : ''}" data-exp-tab="live">▶ Run Live in PE</button>` : ''}
        </div>

        <div class="exp-pane ${activeExpTab === 'mental' ? 'active' : ''}">
          <div class="explain-body">${formatInlineCode(q.explanation)}</div>
          ${q.pseudocode ? `<pre class="q-code" style="margin:10px 0 0">${esc(q.pseudocode)}</pre>` : ''}
        </div>

        ${q.realCode ? `
          <div class="exp-pane ${activeExpTab === 'real' ? 'active' : ''}">
            <pre class="q-code" style="margin:0">${esc(q.realCode)}</pre>
          </div>
        ` : ''}

        ${(q.refs && q.refs.length) || q.peSource ? `
          <div class="exp-pane ${activeExpTab === 'refs' ? 'active' : ''}">
            ${q.refs && q.refs.length ? renderVsCodeLinks(q.refs) : ''}
            ${q.peSource ? `<div class="pe-source-box" style="margin-top:${q.refs && q.refs.length ? '8px' : '0'}">PE Source: ${esc(q.peSource)}</div>` : ''}
          </div>
        ` : ''}

        ${liveLabObj ? `
          <div class="exp-pane ${activeExpTab === 'live' ? 'active' : ''}">
            <div style="font-size:13px;color:#e2e8f0;margin-bottom:6px"><strong>${esc(liveLabObj.title)}</strong> — ${formatInlineCode(liveLabObj.observe)}</div>
            ${renderCmdBox('OK Mode:', liveLabObj.okCmd)}
            ${renderCmdBox('FAULT Mode:', liveLabObj.faultCmd)}
          </div>
        ` : ''}

        ${q.aiTrap ? `<div class="ai-trap-box"><strong>⚠ AI-Generated Code Trap:</strong> ${formatInlineCode(q.aiTrap)}</div>` : ''}
        <div style="display:flex;gap:8px;flex-wrap:wrap">
          ${q.labLink ? `<button class="btn small emerald" data-jump-lab="${q.labLink}">Open Interactive Visual Lab →</button>` : ''}
          ${liveLabObj ? `<button class="btn small" id="jumpPeLabsBtn">Browse All Live PE Labs →</button>` : ''}
        </div>
      </div>
    ` : '';

    const activeModForBar = appState.view === 'module'
      ? window.PE_MODULES.find(m => m.id === appState.activeModuleId)
      : null;

    stage.innerHTML = `
      ${activeModForBar ? renderChapterBar(activeModForBar) : ''}
      <div class="runner-header">
        <div class="runner-meta">
          <strong style="font-size:16px;color:#fff">${esc(headerTitle)}</strong>
          <span class="pill cyan">Q ${appState.qIndex + 1} / ${appState.queue.length}</span>
          ${appState.view === 'exam' && appState.exam ? `<span class="exam-timer" id="examTimerDisplay">${formatTime(appState.exam.secondsLeft)}</span>` : ''}
        </div>
        <div class="runner-meta">
          <button class="btn small ${saved?.rusty ? 'amber' : ''}" id="toggleRustyBtn">
            ${saved?.rusty ? '★ Flagged Rusty' : '☆ Flag Rusty'}
          </button>
          ${appState.view === 'exam' ? `<button class="btn small amber" id="finishExamNowBtn">Finish Exam</button>` : ''}
        </div>
      </div>

      <div class="progress-strip">
        ${appState.queue.map((item, idx) => {
          const st = appState.view === 'exam'
            ? (appState.exam.results[item.id] === true ? 'correct' : appState.exam.results[item.id] === false ? 'wrong' : '')
            : (appState.progress[item.id]?.status || '');
          return `<button class="prog-dot ${idx === appState.qIndex ? 'current' : st}" data-jump-q="${idx}" title="Question ${idx + 1}"></button>`;
        }).join('')}
      </div>

      <div class="q-card">
        <div class="q-badges">
          <span class="pill ${diffColors[q.difficulty] || 'cyan'}">${(q.difficulty || 'core').toUpperCase()}</span>
          <span class="pill amber">${typeLabels[q.type] || q.type}</span>
          ${(q.tags || []).map(t => `<span class="tag">${esc(t)}</span>`).join('')}
        </div>

        <h2 class="q-prompt">${formatInlineCode(q.prompt)}</h2>
        ${q.context ? `<div class="q-context">${formatInlineCode(q.context)}</div>` : ''}
        ${q.image ? `
          <div class="q-image-box" data-zoom-src="${q.image}" data-zoom-cap="${esc(q.imageCaption || '')}">
            <img src="${q.image}" alt="${esc(q.imageCaption || 'Visual reference')}" />
            ${q.imageCaption ? `<div class="q-image-caption">${esc(q.imageCaption)} (click to zoom)</div>` : ''}
          </div>
        ` : ''}

        ${bodyHtml}

        <div class="q-actions">
          <div style="display:flex;gap:8px">
            <button class="btn" id="prevQBtn" ${appState.qIndex === 0 ? 'disabled' : ''}>← Prev</button>
            <button class="btn" id="nextQBtn" ${appState.qIndex >= appState.queue.length - 1 ? 'disabled' : ''}>Next →</button>
          </div>
          <div style="display:flex;gap:8px">
            ${!inter.submitted
              ? `<button class="btn primary" id="submitQBtn" ${canSubmit ? '' : 'disabled'}>Check Answer</button>`
              : `<button class="btn primary" id="continueQBtn">${appState.qIndex < appState.queue.length - 1 ? 'Next Question →' : (appState.view === 'exam' ? 'View Exam Results' : 'Back to Overview')}</button>`
            }
          </div>
        </div>

        ${explainHtml}
      </div>
    `;

    bindQuestionEvents(stage, q);
  }

  function evaluateCurrent(q) {
    if (appState.view === 'exam' && appState.exam && (appState.exam.finished || Date.now() >= appState.exam.deadlineMs)) {
      appState.exam.secondsLeft = 0;
      finishExam();
      return;
    }
    const inter = appState.interaction;
    if (inter.submitted) return;
    let ok = false;

    if (q.type === 'mcq') {
      ok = inter.picked === q.answer;
    } else if (q.type === 'multi-select') {
      const sel = [...inter.selected].sort((a, b) => a - b);
      const ans = [...q.answers].sort((a, b) => a - b);
      ok = sel.length === ans.length && sel.every((v, i) => v === ans[i]);
    } else if (q.type === 'code-audit') {
      const picked = [...inter.pickedLines].sort((a, b) => a - b);
      const bugs = [...q.bugLines].sort((a, b) => a - b);
      const linesOk = picked.length === bugs.length && picked.every((v, i) => v === bugs[i]);
      ok = linesOk && inter.pickedReason === q.answer;
    } else if (q.type === 'api-match') {
      ok = q.pairs.every((_, lIdx) => inter.pairings[lIdx] === lIdx);
    } else if (q.type === 'order') {
      ok = inter.orderItems.every((it, idx) => it.origIdx === idx);
    }

    inter.submitted = true;
    inter.isCorrect = ok;

    const prev = appState.progress[q.id] || { attempts: 0, rusty: false };
    appState.progress[q.id] = {
      status: ok ? 'correct' : 'wrong',
      rusty: ok ? prev.rusty : true,
      attempts: prev.attempts + 1
    };
    if (appState.view === 'exam' && appState.exam) {
      if (!(q.id in appState.exam.results)) {
        appState.exam.results[q.id] = ok;
      }
      appState.exam.interactions[q.id] = inter;
    }
    saveProgress();
    renderStage();
  }

  function bindQuestionEvents(stage, q) {
    const inter = appState.interaction;

    stage.querySelectorAll('[data-mcq-idx]').forEach(btn => {
      btn.addEventListener('click', () => {
        if (inter.submitted) return;
        inter.picked = Number(btn.dataset.mcqIdx);
        renderStage();
      });
    });

    stage.querySelectorAll('[data-multi-idx]').forEach(btn => {
      btn.addEventListener('click', () => {
        if (inter.submitted) return;
        const idx = Number(btn.dataset.multiIdx);
        if (inter.selected.has(idx)) inter.selected.delete(idx);
        else inter.selected.add(idx);
        renderStage();
      });
    });

    stage.querySelectorAll('[data-audit-line]').forEach(row => {
      row.addEventListener('click', () => {
        if (inter.submitted) return;
        const ln = Number(row.dataset.auditLine);
        if (inter.pickedLines.has(ln)) inter.pickedLines.delete(ln);
        else inter.pickedLines.add(ln);
        renderStage();
      });
    });

    stage.querySelectorAll('[data-audit-reason]').forEach(btn => {
      btn.addEventListener('click', () => {
        if (inter.submitted) return;
        inter.pickedReason = Number(btn.dataset.auditReason);
        renderStage();
      });
    });

    stage.querySelectorAll('[data-match-left]').forEach(el => {
      el.addEventListener('click', () => {
        if (inter.submitted) return;
        const lIdx = Number(el.dataset.matchLeft);
        inter.activeLeft = lIdx;
        renderStage();
        const focused = stage.querySelector(`[data-match-left="${lIdx}"]`);
        if (focused) focused.focus();
      });
    });

    stage.querySelectorAll('[data-match-right]').forEach(el => {
      el.addEventListener('click', () => {
        if (inter.submitted || inter.activeLeft === null) return;
        const rOrig = Number(el.dataset.matchRight);
        for (const k of Object.keys(inter.pairings)) {
          if (inter.pairings[k] === rOrig) delete inter.pairings[k];
        }
        inter.pairings[inter.activeLeft] = rOrig;
        inter.activeLeft = null;
        renderStage();
        const focused = stage.querySelector(`[data-match-right="${rOrig}"]`);
        if (focused) focused.focus();
      });
    });

    stage.querySelectorAll('[data-ord-up]').forEach(btn => {
      btn.addEventListener('click', () => {
        const i = Number(btn.dataset.ordUp);
        if (i <= 0) return;
        [inter.orderItems[i - 1], inter.orderItems[i]] = [inter.orderItems[i], inter.orderItems[i - 1]];
        renderStage();
      });
    });

    stage.querySelectorAll('[data-ord-down]').forEach(btn => {
      btn.addEventListener('click', () => {
        const i = Number(btn.dataset.ordDown);
        if (i >= inter.orderItems.length - 1) return;
        [inter.orderItems[i + 1], inter.orderItems[i]] = [inter.orderItems[i], inter.orderItems[i + 1]];
        renderStage();
      });
    });

    stage.querySelectorAll('[data-jump-q]').forEach(dot => {
      dot.addEventListener('click', () => {
        appState.qIndex = Number(dot.dataset.jumpQ);
        resetInteractionForCurrent();
        renderStage();
      });
    });

    const submitBtn = document.getElementById('submitQBtn');
    if (submitBtn) submitBtn.addEventListener('click', () => evaluateCurrent(q));

    const prevBtn = document.getElementById('prevQBtn');
    if (prevBtn) prevBtn.addEventListener('click', () => {
      if (appState.qIndex > 0) {
        appState.qIndex--;
        resetInteractionForCurrent();
        renderStage();
      }
    });

    const nextBtn = document.getElementById('nextQBtn');
    if (nextBtn) nextBtn.addEventListener('click', () => {
      if (appState.qIndex < appState.queue.length - 1) {
        appState.qIndex++;
        resetInteractionForCurrent();
        renderStage();
      }
    });

    const contBtn = document.getElementById('continueQBtn');
    if (contBtn) contBtn.addEventListener('click', () => {
      if (appState.qIndex < appState.queue.length - 1) {
        appState.qIndex++;
        resetInteractionForCurrent();
        renderStage();
      } else if (appState.view === 'exam') {
        finishExam();
      } else {
        openHome();
      }
    });

    const rustyBtn = document.getElementById('toggleRustyBtn');
    if (rustyBtn) rustyBtn.addEventListener('click', () => {
      const prev = appState.progress[q.id] || { status: null, attempts: 0, rusty: false };
      appState.progress[q.id] = { ...prev, rusty: !prev.rusty };
      saveProgress();
      renderStage();
    });

    const finishNow = document.getElementById('finishExamNowBtn');
    if (finishNow) finishNow.addEventListener('click', finishExam);

    stage.querySelectorAll('[data-jump-lab]').forEach(btn => {
      btn.addEventListener('click', () => openLabs(btn.dataset.jumpLab));
    });

    stage.querySelectorAll('[data-exp-tab]').forEach(btn => {
      btn.addEventListener('click', () => {
        appState.interaction.expTab = btn.dataset.expTab;
        renderStage();
      });
    });

    const jumpPeLabs = document.getElementById('jumpPeLabsBtn');
    if (jumpPeLabs) jumpPeLabs.addEventListener('click', openPeLabs);

    stage.querySelectorAll('[data-chap-mode]').forEach(btn => {
      btn.addEventListener('click', () => {
        appState.chapterMode = btn.dataset.chapMode;
        renderStage();
      });
    });
  }

  function renderStage() {
    syncTopbarFilterDisabled();
    const stage = document.getElementById('stage');
    if (appState.view === 'home') renderHome(stage);
    else if (appState.view === 'labs') window.PE_VISUAL_LABS.render(stage);
    else if (appState.view === 'pelabs') renderPeLabsView(stage);
    else if (appState.view === 'module' && appState.chapterMode === 'lesson') {
      const mod = window.PE_MODULES.find(m => m.id === appState.activeModuleId);
      renderLessonReader(stage, mod);
    }
    else renderQuestionRunner(stage);

    // Wire copy buttons
    stage.querySelectorAll('[data-copy-cmd]').forEach(btn => {
      btn.addEventListener('click', () => {
        const text = btn.dataset.copyCmd;
        if (navigator.clipboard && navigator.clipboard.writeText) {
          navigator.clipboard.writeText(text).then(() => {
            btn.textContent = 'Copied!';
            setTimeout(() => { btn.textContent = 'Copy'; }, 1200);
          }).catch(() => {});
        }
      });
    });
  }

  // Persistent delegated lightbox zoom on #stage (survives inner re-renders in visuals.js!)
  document.getElementById('stage').addEventListener('click', e => {
    const el = e.target && e.target.closest ? e.target.closest('[data-zoom-src]') : null;
    if (!el) return;
    document.getElementById('lightboxImg').src = el.dataset.zoomSrc;
    document.getElementById('lightboxCaption').textContent = el.dataset.zoomCap || '';
    document.getElementById('lightbox').classList.remove('hidden');
  });

  // ---------- GLOBAL BINDINGS ----------
  document.querySelectorAll('.nav-btn[data-view]').forEach(btn => {
    btn.addEventListener('click', () => {
      document.getElementById('sidebar').classList.remove('open');
      const v = btn.dataset.view;
      if (v === 'home') openHome();
      else if (v === 'labs') openLabs();
      else if (v === 'pelabs') openPeLabs();
      else if (v === 'audit') openAuditDrill();
      else if (v === 'exam') startExam();
      else if (v === 'missed') openMissedQueue();
    });
  });

  ['searchInput', 'apiFilter', 'diffFilter', 'typeFilter'].forEach(id => {
    document.getElementById(id).addEventListener(id === 'searchInput' ? 'input' : 'change', openSearchResults);
  });

  document.getElementById('mobileMenuBtn').addEventListener('click', () => {
    document.getElementById('sidebar').classList.toggle('open');
  });

  const lb = document.getElementById('lightbox');
  document.getElementById('lightboxClose').addEventListener('click', () => lb.classList.add('hidden'));
  lb.addEventListener('click', e => { if (e.target === lb) lb.classList.add('hidden'); });

  document.getElementById('resetProgressBtn').addEventListener('click', () => {
    if (!confirm('Reset all saved reading & quiz progress and rusty flags?')) return;
    appState.progress = {};
    appState.readPages = {};
    saveProgress();
    saveReadPages();
    renderStage();
  });

  document.getElementById('exportProgressBtn').addEventListener('click', () => {
    const payload = { quiz: appState.progress, readPages: appState.readPages };
    const blob = new Blob([JSON.stringify(payload, null, 2)], { type: 'application/json' });
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = 'phasma-refresher-progress.json';
    a.click();
  });

  // Keyboard shortcuts for fast drilling
  document.addEventListener('keydown', e => {
    if (e.target.tagName === 'INPUT' || e.target.tagName === 'SELECT') return;
    if (e.key === 'Escape') { lb.classList.add('hidden'); return; }
    if (appState.view === 'home' || appState.view === 'labs' || appState.view === 'pelabs' || (appState.view === 'module' && appState.chapterMode === 'lesson') || !appState.queue.length) return;
    const q = appState.queue[appState.qIndex];
    const inter = appState.interaction;

    if (q.type === 'mcq' && !inter.submitted && e.key >= '1' && e.key <= String(q.options.length)) {
      const dispIdx = Number(e.key) - 1;
      const order = inter.optionOrder || q.options.map((_, i) => i);
      inter.picked = order[dispIdx];
      renderStage();
    } else if (e.key === 'Enter') {
      if (e.target && e.target.closest && e.target.closest('button, a, [role="button"]')) return;
      const sub = document.getElementById('submitQBtn');
      const cont = document.getElementById('continueQBtn');
      if (sub && !sub.disabled) sub.click();
      else if (cont) cont.click();
    } else if (e.key === 'ArrowRight') {
      const n = document.getElementById('nextQBtn');
      if (n && !n.disabled) n.click();
    } else if (e.key === 'ArrowLeft') {
      const p = document.getElementById('prevQBtn');
      if (p && !p.disabled) p.click();
    }
  });

  // Boot
  updateSidebarStats();
  renderStage();
})();
