#!/usr/bin/env node
'use strict';

const fs = require('node:fs');
const net = require('node:net');
const os = require('node:os');
const path = require('node:path');
const readline = require('node:readline');

const PROTOCOL_VERSION = '2025-11-25';
const BRIDGE_NAME = 'enginewire-bridge';
const BRIDGE_VERSION = '1.0.0';

const BUILTIN_TOOLS = [
  {
    name: 'enginewire_list_instances',
    description:
      'List all currently running Unreal Engine EngineWire instances on this machine (project name, .uproject path, PID, actual HTTP port, and whether currently selected).',
    inputSchema: {
      type: 'object',
      properties: {},
      additionalProperties: false,
    },
  },
  {
    name: 'enginewire_select_instance',
    description:
      'Select which running Unreal Engine project instance this MCP session routes to. Pass project (project name or full .uproject/directory path), pid, or port.',
    inputSchema: {
      type: 'object',
      properties: {
        project: {
          type: 'string',
          description: 'Project name (e.g. MyGame), project directory, or full .uproject path.',
        },
        pid: {
          type: 'integer',
          description: 'Editor process ID (useful when multiple instances of the same project are open).',
        },
        port: {
          type: 'integer',
          description: 'Actual Native MCP HTTP port.',
        },
      },
      additionalProperties: false,
    },
  },
];

function parseArgs(argv) {
  const opts = {
    project: process.env.UE_PROJECT_PATH || '',
    instancesDir: process.env.ENGINEWIRE_INSTANCES_DIR || '',
    listOnly: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    if (arg === '--list') {
      opts.listOnly = true;
    } else if (arg === '--project' && argv[i + 1]) {
      opts.project = argv[++i];
    } else if (arg.startsWith('--project=')) {
      opts.project = arg.slice('--project='.length);
    } else if (arg === '--instances-dir' && argv[i + 1]) {
      opts.instancesDir = argv[++i];
    } else if (arg.startsWith('--instances-dir=')) {
      opts.instancesDir = arg.slice('--instances-dir='.length);
    }
  }
  return opts;
}

function getGlobalInstancesDir(overrideDir) {
  if (overrideDir) return path.resolve(overrideDir);
  if (process.platform === 'win32') {
    const localAppData = process.env.LOCALAPPDATA || path.join(os.homedir(), 'AppData', 'Local');
    return path.join(localAppData, 'EngineWire', 'instances');
  }
  if (process.platform === 'darwin') {
    return path.join(os.homedir(), 'Library', 'Application Support', 'EngineWire', 'instances');
  }
  const configHome = process.env.XDG_CONFIG_HOME || path.join(os.homedir(), '.config');
  return path.join(configHome, 'EngineWire', 'instances');
}

function isPidAlive(pid) {
  if (!Number.isInteger(pid) || pid <= 0) return false;
  try {
    process.kill(pid, 0);
    return true;
  } catch (err) {
    return err && err.code === 'EPERM';
  }
}

function probeTcp(host, port, timeoutMs = 400) {
  return new Promise((resolve) => {
    const socket = net.createConnection({ host: host || '127.0.0.1', port });
    let done = false;
    const finish = (ok) => {
      if (done) return;
      done = true;
      socket.destroy();
      resolve(ok);
    };
    socket.setTimeout(timeoutMs);
    socket.once('connect', () => finish(true));
    socket.once('timeout', () => finish(false));
    socket.once('error', () => finish(false));
  });
}

function normalizePathForCompare(p) {
  if (!p) return '';
  const resolved = path.resolve(p).replace(/[\\/]+$/, '');
  return process.platform === 'win32' ? resolved.toLowerCase() : resolved;
}

async function discoverInstances(instancesDir) {
  const dir = getGlobalInstancesDir(instancesDir);
  let entries = [];
  try {
    entries = fs.readdirSync(dir).filter((f) => /^instance-\d+\.json$/i.test(f));
  } catch {
    return [];
  }

  const parsed = [];
  for (const name of entries) {
    const fullPath = path.join(dir, name);
    try {
      const raw = fs.readFileSync(fullPath, 'utf8');
      const data = JSON.parse(raw);
      const pid = Number(data.pid);
      const port = Number(data.port);
      if (!Number.isInteger(pid) || !Number.isInteger(port) || port <= 0 || port > 65535) continue;
      if (!isPidAlive(pid)) {
        // Stale record left behind after an unclean editor exit.
        try { fs.unlinkSync(fullPath); } catch { /* ignore */ }
        continue;
      }
      parsed.push({
        pid,
        processStartTimeMs: Number(data.processStartTimeMs || 0),
        startedAt: String(data.startedAt || ''),
        projectName: String(data.projectName || ''),
        projectFilePath: String(data.projectFilePath || ''),
        projectDir: String(data.projectDir || ''),
        savedMcpDir: String(data.savedMcpDir || ''),
        engineVersion: String(data.engineVersion || ''),
        host: String(data.host || '127.0.0.1'),
        port,
        configuredPort: Number(data.configuredPort || port),
        endpoint: String(data.endpoint || `http://${data.host || '127.0.0.1'}:${port}/mcp`),
        registryFile: fullPath,
      });
    } catch {
      // Ignore corrupt or mid-write files.
    }
  }

  const checks = await Promise.all(
    parsed.map(async (inst) => ((await probeTcp(inst.host, inst.port)) ? inst : null))
  );
  const live = checks.filter(Boolean);
  live.sort((a, b) => a.port - b.port || a.projectName.localeCompare(b.projectName) || a.pid - b.pid);
  return live;
}

function readTokenForInstance(inst) {
  const candidates = [];
  if (inst.savedMcpDir) {
    candidates.push(path.join(inst.savedMcpDir, 'scoped-capability-token'));
    candidates.push(path.join(inst.savedMcpDir, 'capability-token'));
  }
  if (inst.projectDir) {
    candidates.push(path.join(inst.projectDir, 'Saved', 'MCP', 'scoped-capability-token'));
    candidates.push(path.join(inst.projectDir, 'Saved', 'MCP', 'capability-token'));
  }
  for (const file of candidates) {
    try {
      if (fs.existsSync(file)) {
        const token = fs.readFileSync(file, 'utf8').trim();
        if (/^[a-f0-9]{64}$/i.test(token)) return token;
      }
    } catch {
      // Try next candidate.
    }
  }
  return '';
}

function matchProject(instances, query) {
  if (!query) return [];
  const trimmed = query.trim();
  const normQuery = normalizePathForCompare(trimmed);
  const lowerQuery = trimmed.toLowerCase();

  // 1. Exact .uproject or project directory match
  const exactPath = instances.filter((inst) => {
    const uproj = normalizePathForCompare(inst.projectFilePath);
    const dir = normalizePathForCompare(inst.projectDir);
    return (uproj && uproj === normQuery) || (dir && dir === normQuery);
  });
  if (exactPath.length > 0) return exactPath;

  // 2. Exact projectName match (case-insensitive)
  const exactName = instances.filter((inst) => inst.projectName.toLowerCase() === lowerQuery);
  if (exactName.length > 0) return exactName;

  // 3. Substring match on projectName or projectFilePath
  return instances.filter(
    (inst) =>
      inst.projectName.toLowerCase().includes(lowerQuery) ||
      inst.projectFilePath.toLowerCase().includes(lowerQuery)
  );
}

function matchByCwd(instances) {
  const cwd = normalizePathForCompare(process.cwd());
  if (!cwd) return [];
  return instances.filter((inst) => {
    const dir = normalizePathForCompare(inst.projectDir);
    if (!dir) return false;
    return cwd === dir || cwd.startsWith(dir + path.sep);
  });
}

function formatCandidates(instances) {
  if (instances.length === 0) {
    return 'No running Unreal Engine EngineWire instances found. Start UE with Enable Native MCP Server enabled.';
  }
  return instances
    .map(
      (i) =>
        `- ${i.projectName || '(unnamed)'} | PID ${i.pid} | ${i.endpoint} | ${i.projectFilePath || i.projectDir}`
    )
    .join('\n');
}

class EngineWireBridge {
  constructor(opts) {
    this.opts = opts;
    this.clientInfo = { name: BRIDGE_NAME, version: BRIDGE_VERSION };
    this.clientCapabilities = {};
    this.clientProtocolVersion = PROTOCOL_VERSION;
    this.selected = null; // Currently bound instance object
    this.pinnedSelector = opts.project ? { project: opts.project } : null;
    this.upstreamSessionId = '';
    this.upstreamProtocolVersion = PROTOCOL_VERSION;
    this.upstreamInitialized = false;
    this.nextInternalId = 1;
  }

  sendMessage(msg) {
    process.stdout.write(JSON.stringify(msg) + '\n');
  }

  sendResult(id, result) {
    if (id === undefined) return;
    this.sendMessage({ jsonrpc: '2.0', id, result });
  }

  sendError(id, code, message, data) {
    if (id === undefined) return;
    const error = { code, message };
    if (data !== undefined) error.data = data;
    this.sendMessage({ jsonrpc: '2.0', id, error });
  }

  resetUpstream() {
    this.upstreamSessionId = '';
    this.upstreamInitialized = false;
  }

  async resolveTargetInstance(forceRefresh = false) {
    const live = await discoverInstances(this.opts.instancesDir);

    // Keep current selection if it is still live and on the same endpoint.
    if (!forceRefresh && this.selected) {
      const stillAlive = live.find(
        (i) =>
          i.pid === this.selected.pid &&
          i.processStartTimeMs === this.selected.processStartTimeMs &&
          i.port === this.selected.port
      );
      if (stillAlive) {
        this.selected = stillAlive;
        return { instance: stillAlive, live };
      }
      // The previously selected editor exited or restarted on a new port.
      const prevProject = this.selected.projectFilePath || this.selected.projectName;
      this.selected = null;
      this.resetUpstream();
      if (prevProject && !this.pinnedSelector) {
        const sameProject = matchProject(live, prevProject);
        if (sameProject.length === 1) {
          this.selected = sameProject[0];
          return { instance: sameProject[0], live };
        }
      }
    }

    if (this.pinnedSelector) {
      let matched = live;
      if (this.pinnedSelector.pid) {
        matched = matched.filter((i) => i.pid === this.pinnedSelector.pid);
      }
      if (this.pinnedSelector.port) {
        matched = matched.filter((i) => i.port === this.pinnedSelector.port);
      }
      if (this.pinnedSelector.project) {
        matched = matchProject(matched, this.pinnedSelector.project);
      }
      if (matched.length === 1) {
        this.selected = matched[0];
        return { instance: matched[0], live };
      }
      return {
        instance: null,
        live,
        reason:
          matched.length === 0
            ? `Target project not found among running EngineWire instances.\nAvailable instances:\n${formatCandidates(live)}`
            : `Multiple running instances match the target selector. Call enginewire_select_instance with a specific pid:\n${formatCandidates(matched)}`,
      };
    }

    if (live.length === 0) {
      return { instance: null, live, reason: formatCandidates(live) };
    }

    if (live.length === 1) {
      this.selected = live[0];
      return { instance: live[0], live };
    }

    // Multiple live instances: prefer the one matching cwd if unique.
    const byCwd = matchByCwd(live);
    if (byCwd.length === 1) {
      this.selected = byCwd[0];
      return { instance: byCwd[0], live };
    }

    return {
      instance: null,
      live,
      reason:
        `Multiple Unreal Engine instances are running (${live.length}). ` +
        `Call enginewire_select_instance with project, pid, or port to choose one:\n${formatCandidates(live)}`,
    };
  }

  async postUpstream(inst, payload, { includeSession = true, forwardNotifications = true } = {}) {
    const headers = {
      'Content-Type': 'application/json',
      Accept: 'application/json, text/event-stream',
      'MCP-Protocol-Version': this.upstreamProtocolVersion,
    };
    const token = readTokenForInstance(inst);
    if (token) {
      headers['X-MCP-Capability-Token'] = token;
    }
    if (includeSession && this.upstreamSessionId) {
      headers['Mcp-Session-Id'] = this.upstreamSessionId;
    }

    const res = await fetch(inst.endpoint, {
      method: 'POST',
      headers,
      body: JSON.stringify(payload),
    });

    const newSessionId = res.headers.get('mcp-session-id');
    if (newSessionId) {
      this.upstreamSessionId = newSessionId;
    }

    if (res.status === 202 || res.status === 204) {
      return { status: res.status, message: null };
    }

    const contentType = (res.headers.get('content-type') || '').toLowerCase();
    if (!res.ok) {
      const errText = await res.text().catch(() => '');
      const err = new Error(`Upstream HTTP ${res.status}: ${errText || res.statusText}`);
      err.httpStatus = res.status;
      throw err;
    }

    if (contentType.includes('text/event-stream')) {
      let finalMessage = null;
      const reader = res.body.getReader();
      const decoder = new TextDecoder('utf-8');
      let buffer = '';
      while (true) {
        const { value, done } = await reader.read();
        if (done) break;
        buffer += decoder.decode(value, { stream: true });
        let sepIdx;
        while ((sepIdx = buffer.search(/\r?\n\r?\n/)) !== -1) {
          const rawEvent = buffer.slice(0, sepIdx);
          const sepMatch = buffer.slice(sepIdx).match(/^\r?\n\r?\n/);
          buffer = buffer.slice(sepIdx + (sepMatch ? sepMatch[0].length : 2));
          const dataLines = [];
          for (const line of rawEvent.split(/\r?\n/)) {
            if (line.startsWith('data:')) {
              dataLines.push(line.slice(5).trimStart());
            }
          }
          if (dataLines.length === 0) continue;
          const dataStr = dataLines.join('\n');
          try {
            const parsed = JSON.parse(dataStr);
            if (parsed && parsed.id !== undefined) {
              finalMessage = parsed;
            } else if (forwardNotifications && parsed && parsed.method) {
              this.sendMessage(parsed);
            }
          } catch {
            // Ignore non-JSON keepalive frames.
          }
        }
      }
      return { status: res.status, message: finalMessage };
    }

    const text = await res.text();
    if (!text.trim()) return { status: res.status, message: null };
    return { status: res.status, message: JSON.parse(text) };
  }

  async ensureUpstreamInitialized(inst) {
    if (this.upstreamInitialized && this.upstreamSessionId) return;
    this.resetUpstream();
    const initId = `bridge-init-${this.nextInternalId++}`;
    const initResp = await this.postUpstream(
      inst,
      {
        jsonrpc: '2.0',
        id: initId,
        method: 'initialize',
        params: {
          protocolVersion: this.clientProtocolVersion || PROTOCOL_VERSION,
          capabilities: this.clientCapabilities || {},
          clientInfo: this.clientInfo || { name: BRIDGE_NAME, version: BRIDGE_VERSION },
        },
      },
      { includeSession: false, forwardNotifications: false }
    );
    if (initResp.message && initResp.message.error) {
      throw new Error(initResp.message.error.message || 'Upstream initialize failed');
    }
    if (initResp.message && initResp.message.result && initResp.message.result.protocolVersion) {
      this.upstreamProtocolVersion = initResp.message.result.protocolVersion;
    }
    this.upstreamInitialized = true;
    await this.postUpstream(
      inst,
      { jsonrpc: '2.0', method: 'notifications/initialized', params: {} },
      { includeSession: true, forwardNotifications: false }
    ).catch(() => {});
  }

  async forwardRequest(msg) {
    for (let attempt = 0; attempt < 2; attempt++) {
      const { instance, reason } = await this.resolveTargetInstance(attempt > 0);
      if (!instance) {
        return { error: { code: -32002, message: reason } };
      }
      try {
        await this.ensureUpstreamInitialized(instance);
        const resp = await this.postUpstream(instance, msg, {
          includeSession: true,
          forwardNotifications: true,
        });
        return { response: resp.message };
      } catch (err) {
        const retryable =
          attempt === 0 &&
          (!err.httpStatus || err.httpStatus === 404 || err.httpStatus === 400 || err.httpStatus >= 500);
        this.resetUpstream();
        if (!retryable) {
          return {
            error: {
              code: -32003,
              message: `EngineWire upstream error (${instance.projectName} @ ${instance.endpoint}): ${err.message}`,
            },
          };
        }
      }
    }
    return { error: { code: -32003, message: 'Failed to communicate with EngineWire upstream.' } };
  }

  async handleBuiltinTool(name, args) {
    if (name === 'enginewire_list_instances') {
      const live = await discoverInstances(this.opts.instancesDir);
      const summary = {
        selectedPid: this.selected ? this.selected.pid : null,
        selectedProject: this.selected ? this.selected.projectName : null,
        selectedEndpoint: this.selected ? this.selected.endpoint : null,
        count: live.length,
        instances: live.map((i) => ({
          projectName: i.projectName,
          projectFilePath: i.projectFilePath,
          projectDir: i.projectDir,
          pid: i.pid,
          port: i.port,
          configuredPort: i.configuredPort,
          endpoint: i.endpoint,
          engineVersion: i.engineVersion,
          selected: Boolean(this.selected && this.selected.pid === i.pid && this.selected.port === i.port),
        })),
      };
      return {
        content: [{ type: 'text', text: JSON.stringify(summary, null, 2) }],
      };
    }

    if (name === 'enginewire_select_instance') {
      const live = await discoverInstances(this.opts.instancesDir);
      let matched = live;
      if (args && args.pid !== undefined) {
        matched = matched.filter((i) => i.pid === Number(args.pid));
      }
      if (args && args.port !== undefined) {
        matched = matched.filter((i) => i.port === Number(args.port));
      }
      if (args && args.project) {
        matched = matchProject(matched, String(args.project));
      }
      if (matched.length === 0) {
        return {
          isError: true,
          content: [
            {
              type: 'text',
              text: `No matching EngineWire instance found.\nAvailable instances:\n${formatCandidates(live)}`,
            },
          ],
        };
      }
      if (matched.length > 1) {
        return {
          isError: true,
          content: [
            {
              type: 'text',
              text: `Multiple instances matched; specify pid or port:\n${formatCandidates(matched)}`,
            },
          ],
        };
      }
      const chosen = matched[0];
      const changed = !this.selected || this.selected.pid !== chosen.pid || this.selected.port !== chosen.port;
      this.selected = chosen;
      this.pinnedSelector = {
        pid: chosen.pid,
        project: chosen.projectFilePath || chosen.projectName,
      };
      if (changed) {
        this.resetUpstream();
        this.sendMessage({ jsonrpc: '2.0', method: 'notifications/tools/list_changed' });
      }
      return {
        content: [
          {
            type: 'text',
            text: `Selected EngineWire instance: ${chosen.projectName} (PID ${chosen.pid}) at ${chosen.endpoint}`,
          },
        ],
      };
    }

    return null;
  }

  async handleMessage(msg) {
    if (!msg || typeof msg !== 'object') return;
    const { id, method, params } = msg;

    if (method === 'initialize') {
      if (params && params.clientInfo) this.clientInfo = params.clientInfo;
      if (params && params.capabilities) this.clientCapabilities = params.capabilities;
      if (params && typeof params.protocolVersion === 'string' && params.protocolVersion) {
        this.clientProtocolVersion = params.protocolVersion;
      }
      const { instance, live } = await this.resolveTargetInstance(true);
      let instructions =
        'EngineWire universal multi-project bridge. Use enginewire_list_instances / enginewire_select_instance to inspect or switch between running Unreal Engine projects.';
      if (instance) {
        instructions += ` Currently connected to ${instance.projectName} (${instance.endpoint}).`;
      } else if (live.length > 1) {
        instructions += ` Multiple editors are running (${live.map((i) => `${i.projectName}:${i.port}`).join(', ')}); call enginewire_select_instance before editing.`;
      }
      this.sendResult(id, {
        protocolVersion: this.clientProtocolVersion || PROTOCOL_VERSION,
        capabilities: {
          tools: { listChanged: true },
          resources: {},
          prompts: {},
        },
        serverInfo: { name: BRIDGE_NAME, version: BRIDGE_VERSION },
        instructions,
      });
      return;
    }

    if (method === 'notifications/initialized') {
      return;
    }

    if (method === 'ping') {
      this.sendResult(id, {});
      return;
    }

    if (method === 'tools/list') {
      const { instance } = await this.resolveTargetInstance(false);
      if (!instance) {
        this.sendResult(id, { tools: BUILTIN_TOOLS });
        return;
      }
      const { response, error } = await this.forwardRequest({
        jsonrpc: '2.0',
        id: `bridge-tools-${this.nextInternalId++}`,
        method: 'tools/list',
        params: params || {},
      });
      if (error || !response || !response.result || !Array.isArray(response.result.tools)) {
        this.sendResult(id, { tools: BUILTIN_TOOLS });
        return;
      }
      this.sendResult(id, {
        ...response.result,
        tools: [...BUILTIN_TOOLS, ...response.result.tools],
      });
      return;
    }

    if (method === 'tools/call' && params && (params.name === 'enginewire_list_instances' || params.name === 'enginewire_select_instance')) {
      const result = await this.handleBuiltinTool(params.name, params.arguments || {});
      this.sendResult(id, result);
      return;
    }

    // Notifications without id
    if (id === undefined) {
      const { instance } = await this.resolveTargetInstance(false);
      if (instance && this.upstreamInitialized) {
        await this.postUpstream(instance, msg, { includeSession: true, forwardNotifications: false }).catch(() => {});
      }
      return;
    }

    const { response, error } = await this.forwardRequest(msg);
    if (error) {
      this.sendError(id, error.code, error.message);
      return;
    }
    if (!response) {
      this.sendError(id, -32603, 'Empty response from EngineWire upstream.');
      return;
    }
    // Preserve the client's original request id
    this.sendMessage({ ...response, id });
  }
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  if (opts.listOnly) {
    const live = await discoverInstances(opts.instancesDir);
    process.stdout.write(JSON.stringify(live, null, 2) + '\n');
    return;
  }

  const bridge = new EngineWireBridge(opts);
  const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });
  rl.on('line', (line) => {
    const trimmed = line.trim();
    if (!trimmed) return;
    let parsed;
    try {
      parsed = JSON.parse(trimmed);
    } catch (err) {
      bridge.sendError(null, -32700, `Invalid JSON: ${err.message}`);
      return;
    }
    bridge.handleMessage(parsed).catch((err) => {
      bridge.sendError(parsed.id, -32603, err && err.message ? err.message : String(err));
    });
  });
}

if (require.main === module) {
  main().catch((err) => {
    process.stderr.write(`enginewire-bridge fatal: ${err.message}\n`);
    process.exitCode = 1;
  });
}

module.exports = { discoverInstances, matchProject, readTokenForInstance, EngineWireBridge };
