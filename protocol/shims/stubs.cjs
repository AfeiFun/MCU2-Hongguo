// Lightweight stubs for unused Node/Electron modules referenced optionally by upstream native modules
module.exports = {
  // fs
  existsSync: () => false,
  readFileSync: () => { throw new Error('fs disabled in QuickJS protocol sandbox'); },
  writeFileSync: () => {},
  mkdirSync: () => {},
  renameSync: () => {},
  unlinkSync: () => {},
  statSync: () => { throw new Error('fs disabled'); },
  // path
  join: (...p) => p.filter(Boolean).join('/'),
  dirname: p => String(p || '').replace(/\/[^/]*$/, '') || '.',
  basename: p => String(p || '').replace(/^.*\//, ''),
  extname: p => { const m = /\.[^./]+$/.exec(String(p || '')); return m ? m[0] : ''; },
  resolve: (...p) => p.filter(Boolean).join('/'),
  // os
  tmpdir: () => '/tmp',
  homedir: () => '/tmp',
  platform: () => 'linux',
  arch: () => 'x64',
  // net / http / https
  isIP: s => (/^\d{1,3}(\.\d{1,3}){3}$/.test(String(s)) ? 4 : /:/.test(String(s)) ? 6 : 0),
  BlockList: class BlockList {
    addAddress() {}
    addSubnet() {}
    addRange() {}
    check() { return false; }
  },
  Agent: class Agent {
    constructor() {}
    getName() { return 'direct'; }
    addRequest() {}
  },
  // dns
  promises: { lookup: async () => { throw new Error('dns disabled'); } },
  lookup: (_h, cb) => cb(new Error('dns disabled')),
  // child_process
  execFile: () => { throw new Error('child_process disabled'); },
  spawn: () => { throw new Error('child_process disabled'); },
  // electron
  app: null,
  net: null,
};
