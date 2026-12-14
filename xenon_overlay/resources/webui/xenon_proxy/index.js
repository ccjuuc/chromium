import {sendWithPromise} from 'chrome://resources/js/cr.js';

const MAX_PROBES = 3;
const BUILTIN_ID = -1;
const elements = Object.fromEntries(Array.from(
    document.querySelectorAll('[id]'), element => [element.id, element]));
const freshResults = new Map();
const pending = new Set();
let state;
let changing = false;
let batch = null;

const patterns = elements['proxy-patterns'];
const list = elements['node-list'];

function announce(message) {
  elements['page-status'].textContent = message;
}

function showError(message) {
  const notice = elements['page-error'];
  notice.textContent = message;
  notice.hidden = !message;
}

function testStatus(node) {
  if (pending.has(node.id)) {
    return {kind: 'pending', text: '测试中…'};
  }
  const result = freshResults.get(node.id);
  if (result) {
    return result.ok ? {kind: 'ok', text: `通过 · ${result.ms} ms`} :
                       {kind: 'failed', text: result.error || '未通过'};
  }
  if (node.passed < 0) {
    return {kind: 'untested', text: '未测试'};
  }
  return {
    kind: ['failed', 'partial', 'ok'][node.passed],
    text: `${node.testedOn || '上次测试'} · ${node.passed}/2`,
  };
}

function visibleNodes() {
  const query = elements['node-search'].value.trim().toLocaleLowerCase();
  const protocol = elements['protocol-filter'].value;
  const status = elements['status-filter'].value;
  return (state?.nodes ?? []).filter(node =>
      node.name.toLocaleLowerCase().includes(query) &&
      (protocol === 'all' || node.protocol === protocol) &&
      (status === 'all' || testStatus(node).kind === status));
}

function renderRows(nodes) {
  const focus = document.activeElement;
  const focusedRow = focus.closest('[data-node-id]');
  const focusedId = focusedRow?.dataset.nodeId;
  const focusedAction = focus.dataset.action;
  const fragment = document.createDocumentFragment();
  let nextFocus;
  for (const node of nodes) {
    const row = elements['node-row'].content.firstElementChild.cloneNode(true);
    row.dataset.nodeId = node.id;
    row.dataset.active = node.id === state.activeId;
    row.querySelector('[data-field="name"]').textContent = node.name;
    row.querySelector('[data-field="tls"]').hidden = !node.insecure;
    const protocol = row.querySelector('[data-field="protocol"]');
    protocol.textContent = node.protocol;
    protocol.hidden = !node.protocol;
    row.querySelector('[data-field="builtin"]').hidden = !node.builtin;
    const transport = row.querySelector('[data-field="transport"]');
    transport.textContent = node.transport;
    transport.hidden = !node.transport;
    const status = row.querySelector('[data-field="status"]');
    const result = testStatus(node);
    status.dataset.status = result.kind;
    status.textContent = result.text;
    if (!freshResults.has(node.id) && node.testedOn) {
      status.title = node.testedOn;
    }

    const select = row.querySelector('[data-action="select"]');
    const active = node.id === state.activeId;
    select.textContent = active ?
        (state.patterns.trim() ? '使用中' : '已选') : '选择';
    select.disabled = active || changing || !state.editable;
    select.setAttribute('aria-label', select.textContent + node.name);
    const probe = row.querySelector('[data-action="probe"]');
    probe.disabled = !state.editable || changing || batch !== null || pending.has(node.id) ||
        pending.size >= MAX_PROBES;
    probe.setAttribute('aria-label', '测试 ' + node.name);
    if (row.dataset.nodeId === focusedId) {
      nextFocus = focusedAction === 'select' ? select : probe;
    }
    fragment.append(row);
  }
  list.replaceChildren(fragment);
  if (focusedRow) {
    if (nextFocus && !nextFocus.disabled) {
      nextFocus.focus({preventScroll: true});
    } else {
      elements['node-search'].focus({preventScroll: true});
    }
  }
}

function render() {
  const nodes = visibleNodes();
  const count = state?.nodes.length ?? 0;
  elements['node-count'].textContent = state ? `${nodes.length} / ${count}` : '';
  elements['tls-notice'].hidden = !state?.nodes.some(node => node.insecure);
  elements['reload-catalog'].disabled = changing || pending.size > 0 || !!batch;
  elements['restore-default'].disabled =
      changing || !state?.editable || state.activeId === BUILTIN_ID;
  elements['batch-test'].disabled =
      !state?.editable || changing || !!batch || pending.size > 0 || nodes.length === 0;
  elements['stop-tests'].hidden = !batch || batch.stopped;
  patterns.disabled = changing || !state?.editable;
  elements['save-patterns'].disabled =
      patterns.disabled || patterns.value.trim() === state.patterns.trim();
  const routingStatus = elements['routing-status'];

  if (state) {
    const active = state.nodes.find(node => node.id === state.activeId);
    elements['active-name'].textContent = active?.name ??
        (state.activeId === BUILTIN_ID ? '内置默认代理' : '未列出的代理');
    const routingEnabled = !!state.patterns.trim();
    routingStatus.dataset.enabled = state.editable && routingEnabled;
    routingStatus.textContent = !state.editable ? '由其他设置控制' :
        (routingEnabled ? '已开启' : '已关闭 · 全部直连');
    elements['disable-routing'].disabled = patterns.disabled || !routingEnabled;
  }
  const empty = elements['node-empty'];
  empty.hidden = !state || nodes.length > 0;
  empty.textContent = count ? '没有匹配的节点' : '节点目录为空';
  renderRows(nodes);
}

function applyState(next, resetResults) {
  if (resetResults) {
    freshResults.clear();
    updateBatchStatus('');
  } else {
    for (const [id, result] of freshResults) {
      if (!next.nodes.some(node => node.id === id && node.name === result.name)) {
        freshResults.delete(id);
      }
    }
  }
  if (!state || patterns.value === state.patterns ||
      patterns.value.trim() === next.patterns.trim()) {
    patterns.value = next.patterns;
  }
  state = next;
}

async function changeState(message, args, failure, success) {
  if (changing) {
    return;
  }
  changing = true;
  showError('');
  render();
  try {
    const next = await sendWithPromise(message, ...args);
    applyState(next, message === 'getProxyState');
    if (message === 'setProxyPatterns' && !next.error) {
      patterns.value = next.patterns;
    }
    const catalogError = next.catalogError ?
        '本地节点目录无法读取，请检查文件或重新导入。内置节点仍可使用。' : '';
    showError(next.editable ? next.error || catalogError :
        '当前代理由系统、策略或其他配置控制，无法在此修改或测试。');
    if (success && !next.error && !(catalogError && message === 'getProxyState')) {
      announce(success);
    }
  } catch {
    showError(failure);
  } finally {
    changing = false;
    render();
  }
}

function updateBatchStatus(text) {
  const progress = elements['batch-progress'];
  progress.hidden = !text;
  progress.textContent = text;
}

async function probe(node) {
  pending.add(node.id);
  render();
  try {
    const result = await sendWithPromise('probeProxyNode', node.id);
    freshResults.set(node.id, {...result, name: node.name});
  } catch {
    freshResults.set(node.id, {ok: false, error: '测试失败', name: node.name});
  } finally {
    pending.delete(node.id);
    render();
  }
}

async function runBatch() {
  if (changing || batch || pending.size) {
    return;
  }
  const queue = visibleNodes();
  const total = queue.length;
  if (!total) {
    return;
  }
  const job = {stopped: false};
  batch = job;
  let nextIndex = 0;
  let finished = 0;
  updateBatchStatus(`已完成 0 / ${total}`);
  const worker = async () => {
    while (!job.stopped && nextIndex < total) {
      await probe(queue[nextIndex++]);
      ++finished;
      if (!job.stopped) {
        updateBatchStatus(`已完成 ${finished} / ${total}`);
      }
    }
  };
  await Promise.all(Array.from({length: Math.min(total, MAX_PROBES)}, worker));
  updateBatchStatus(job.stopped ? `已停止，完成 ${finished} / ${total}` :
                                 `测试完成 ${finished} / ${total}`);
  batch = null;
  render();
}

function selectNode(id) {
  if (state?.editable) {
    void changeState('selectProxyNode', [id], '未能选择代理。', '代理已选择。');
  }
}

elements['node-search'].addEventListener('input', render);
elements['protocol-filter'].addEventListener('change', render);
elements['status-filter'].addEventListener('change', render);
elements['reload-catalog'].addEventListener('click', () => {
  void changeState('getProxyState', [], '无法读取代理节点目录。', '目录已加载。');
});
elements['restore-default'].addEventListener('click', () => selectNode(BUILTIN_ID));
elements['batch-test'].addEventListener('click', runBatch);
elements['stop-tests'].addEventListener('click', () => {
  if (!batch) {
    return;
  }
  batch.stopped = true;
  updateBatchStatus('已停止排队，正在等待已发出的测试。');
  render();
  elements['node-search'].focus({preventScroll: true});
});
patterns.addEventListener('input', () => {
  render();
});
elements['disable-routing'].addEventListener('click', () => {
  if (state?.editable && !changing) {
    void changeState('setProxyPatterns', [''], '无法关闭分流。', '分流已关闭。');
  }
});
elements['routes-form'].addEventListener('submit', event => {
  event.preventDefault();
  if (!state?.editable || changing) {
    return;
  }
  const value = patterns.value.trim();
  void changeState('setProxyPatterns', [value], '无法保存分流域名，请检查格式。',
                   value ? '分流域名已保存。' : '分流已关闭。');
});
list.addEventListener('click', event => {
  const button = event.target.closest('[data-action]');
  const id = Number(button?.closest('[data-node-id]')?.dataset.nodeId);
  const node = state?.nodes.find(item => item.id === id);
  if (!node || !button || button.disabled) {
    return;
  }
  if (button.dataset.action === 'select') {
    selectNode(id);
  } else if (!batch && pending.size < MAX_PROBES && !pending.has(id)) {
    void probe(node).then(() => announce(node.name + ' ' + testStatus(node).text));
  }
});

void changeState('getProxyState', [], '无法读取代理节点目录。');
