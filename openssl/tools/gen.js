#!/usr/bin/env node
/*
 * gen.js - rebuild the pruned OpenSSL tree that fibjs compiles.
 *
 * The tree under ../ (include/, src/ and cmake/) is not built by running
 * OpenSSL's build system.  It is a snapshot:
 *
 *   include/   public and internal headers, with a portable configuration.h
 *   src/       the compilable subset of crypto/, providers/ and ssl/
 *   cmake/     one source list + assembler defines per build target
 *
 * This script produces that snapshot from a pristine OpenSSL source tree.
 * It only *generates* files: Configure + `make build_generated`, the
 * generated C/header targets, and the perlasm assembly targets.  No object
 * file is compiled, so a full run over every target takes a few minutes
 * instead of a few hours.
 *
 * Usage:
 *   fibjs tools/gen.js                 # or: node tools/gen.js
 *   fibjs tools/gen.js --targets linux_x64,linux_arm64
 *   fibjs tools/gen.js --src /path/to/openssl-src --skip-generation
 *
 * The source tree is expected at build/openssl-<version> (see upgrade.md).
 */

'use strict';

const fs = require('fs');
const os = require('os');
const path = require('path');
const cp = require('child_process');

const ROOT = path.resolve(__dirname, '..');        // vender/openssl
const VENDER = path.resolve(ROOT, '..');            // vender
const BUILD = path.join(ROOT, 'build');

const meta = require('./targets.json');
const common_config = require('./gen_config.json');

const CONFIG_HEADERS = new Set([
    'openssl/configuration.h',
    'crypto/dso_conf.h'
]);

// --------------------------------------------------------------------------
// command line
// --------------------------------------------------------------------------

const argv = process.argv.slice(2);
function argValue(name, fallback) {
    const i = argv.indexOf('--' + name);
    if (i === -1)
        return fallback;
    if (i + 1 >= argv.length)
        return true;
    return argv[i + 1];
}
function hasArg(name) {
    return argv.indexOf('--' + name) !== -1;
}

const VERSION = String(argValue('version', meta.version));
const SRC = path.resolve(String(argValue('src', path.join(BUILD, 'openssl-' + VERSION))));
const JOBS = String(argValue('jobs', Math.max(1, os.cpus().length)));
const SKIP_GENERATION = hasArg('skip-generation');
const NO_PATCH = hasArg('no-patch');

let selected = meta.targets;
const targetArg = argValue('targets', null);
if (targetArg) {
    const names = String(targetArg).split(',').map(s => s.trim()).filter(Boolean);
    selected = meta.targets.filter(t => names.indexOf(t.name) !== -1);
    if (selected.length != names.length) {
        const known = meta.targets.map(t => t.name).join(', ');
        throw new Error('unknown --targets entry, known targets: ' + known);
    }
}

// The headers are shared by every target.  Generate them once, from the
// first target, even when the caller only asks for a subset.
const header_target = meta.targets[0];
if (!selected.some(t => t.name === header_target.name))
    selected = [header_target].concat(selected);

// --------------------------------------------------------------------------
// small helpers
// --------------------------------------------------------------------------

function log(msg) {
    console.log(msg);
}

function ensureDir(dir) {
    fs.mkdirSync(dir, { recursive: true });
}

function rmrf(dir) {
    if (fs.rmSync)
        fs.rmSync(dir, { recursive: true, force: true });
    else if (fs.rmdirSync)
        fs.rmdirSync(dir, { recursive: true });
    else
        throw new Error('no recursive remove available');
}

function copyFile(src, dst) {
    ensureDir(path.dirname(dst));
    // OpenSSL 4.1 generates some headers read-only (file-from-stdout.pl
    // chmods them).  Overwriting them from another target must not fail.
    try {
        fs.chmodSync(dst, 0o644);
    } catch (e) {
    }
    fs.copyFileSync(src, dst);
    try {
        fs.chmodSync(dst, 0o644);
    } catch (e) {
    }
}

function commandExists(cmd) {
    if (cmd.indexOf(path.sep) !== -1 || cmd.indexOf('/') !== -1)
        return fs.existsSync(cmd);
    if (process.platform === 'win32') {
        const r = cp.spawnSync('where', [cmd], { stdio: 'ignore' });
        return r.status === 0;
    }
    const r = cp.spawnSync('sh', ['-c', 'command -v "$1"', 'sh', cmd],
        { stdio: 'ignore' });
    return r.status === 0;
}

function run(cmd, args, opts) {
    opts = opts || {};
    const r = cp.spawnSync(cmd, args, {
        cwd: opts.cwd || ROOT,
        env: opts.env || process.env,
        stdio: opts.stdio || 'inherit'
    });
    if (r.error)
        throw new Error(cmd + ' failed: ' + r.error.message);
    if (r.status !== 0)
        throw new Error(cmd + ' ' + args.join(' ') + ' failed with status ' +
            r.status + (opts.cwd ? ' (cwd ' + opts.cwd + ')' : ''));
    return r;
}

function runOutput(cmd, args, opts) {
    opts = opts || {};
    const r = cp.spawnSync(cmd, args, {
        cwd: opts.cwd || ROOT,
        env: opts.env || process.env,
        encoding: 'utf8',
        stdio: ['ignore', 'pipe', 'pipe']
    });
    if (r.error)
        return null;
    if (r.status !== 0)
        return null;
    return r.stdout;
}

function walkFiles(dir, cb) {
    let entries;
    try {
        entries = fs.readdirSync(dir, { withFileTypes: true });
    } catch (e) {
        return;
    }
    for (const ent of entries) {
        const p = path.join(dir, ent.name);
        if (ent.isDirectory())
            walkFiles(p, cb);
        else if (ent.isFile())
            cb(p);
    }
}

function relUnix(from, to) {
    return path.relative(from, to).split(path.sep).join('/');
}

function isUnder(file, dir) {
    const f = path.resolve(file);
    const d = path.resolve(dir);
    return f === d || f.indexOf(d + path.sep) === 0;
}

function normalizeGenerated(text) {
    // Only the generated-by banner differs between the makefile flavours.
    return text.replace(/\r\n/g, '\n')
        .split('\n')
        .filter(l => l.indexOf('Generated by ') === -1)
        .join('\n');
}

// The generated-by banner embeds the location of the source tree.  Keep only
// the part inside that tree so the snapshot does not change when the tarball
// is extracted somewhere else.
function stableGeneratedText(text) {
    const marker = 'openssl-' + VERSION + '/';

    function insideSrc(file) {
        const norm = file.replace(/\\/g, '/');
        const i = norm.lastIndexOf(marker);
        return i === -1 ? norm : norm.slice(i);
    }

    return text.replace(/Generated by ([A-Za-z0-9._]+) from ([^\r\n]+)/g,
        function (all, kind, files) {
            return 'Generated by ' + kind + ' from '
                + files.split(', ').map(insideSrc).join(', ');
        });
}

function copyGeneratedText(src, dst) {
    ensureDir(path.dirname(dst));
    fs.writeFileSync(dst, stableGeneratedText(readText(src)));
    try {
        fs.chmodSync(dst, 0o644);
    } catch (e) {
    }
}

function readText(file) {
    return fs.readFileSync(file, 'utf8').replace(/\r\n/g, '\n');
}

// --------------------------------------------------------------------------
// target configuration
// --------------------------------------------------------------------------

function pickCompiler(target) {
    if (target.os === 'windows')
        return null;

    const prefix = target.cc_prefix;
    if (prefix) {
        const cand = prefix + 'gcc';
        if (fs.existsSync(cand) || commandExists(cand))
            return cand;
    }
    return process.env.CC || 'cc';
}

function targetEnv(target, extra) {
    const env = Object.assign({}, process.env, extra || {});
    if (target.os === 'windows') {
        // OpenSSL refuses to configure VC-* targets with a Unix perl unless
        // this is set; only assembly is generated here, no cl.exe is invoked.
        env.CONFIGURE_INSIST = '1';
    } else {
        const cc = pickCompiler(target);
        if (cc) {
            env.CC = cc;
            // some perlasm scripts look at CXX/AS too; a best effort is fine
            const ar = cc.replace(/gcc$/, 'ar');
            const ld = cc.replace(/gcc$/, 'ld');
            if (ar != cc && fs.existsSync(ar))
                env.AR = ar;
            if (ld != cc && fs.existsSync(ld))
                env.LD = ld;
        }
    }
    return env;
}

let fake_nasm_dir = null;
function ensureNasm(env) {
    if (commandExists('nasm'))
        return;

    if (process.platform === 'win32')
        throw new Error('nasm not found; install NASM and put it in PATH');

    if (!fake_nasm_dir) {
        fake_nasm_dir = path.join(BUILD, 'tools');
        ensureDir(fake_nasm_dir);
        const fake = path.join(fake_nasm_dir, 'nasm');
        fs.writeFileSync(fake,
            '#!/bin/sh\n' +
            'echo "NASM version 2.15.05 compiled on Jan  1 2026"\n');
        fs.chmodSync(fake, 0o755);
    }
    env.PATH = fake_nasm_dir + path.delimiter + (env.PATH || '');
}

// --------------------------------------------------------------------------
// Unix Makefile parsing
// --------------------------------------------------------------------------

function joinContinuations(text) {
    const lines = text.split('\n');
    const out = [];
    let buf = '';
    for (const line of lines) {
        if (line.endsWith('\\')) {
            buf += line.slice(0, -1) + ' ';
        } else {
            out.push(buf + line);
            buf = '';
        }
    }
    if (buf)
        out.push(buf);
    return out;
}

function recipeAfter(lines, index) {
    const recipe = [];
    for (let i = index + 1; i < lines.length; i++) {
        const l = lines[i];
        if (!(l.startsWith('\t') || l.startsWith(' ')))
            break;
        recipe.push(l.trim());
    }
    return recipe;
}

function unixGeneratedTargets(makefile) {
    const lines = joinContinuations(readText(makefile));
    const targets = [];
    for (let i = 0; i < lines.length; i++) {
        const m = /^((?:include|crypto|providers|ssl)\/[^\s:]+\.(?:h|c)):\s*(.*)$/.exec(lines[i]);
        if (!m)
            continue;
        const recipe = recipeAfter(lines, i).join(' ');
        if (m[2].indexOf('.in') !== -1 ||
            recipe.indexOf('dofile.pl') !== -1 ||
            recipe.indexOf('file-from-stdout.pl') !== -1)
            targets.push(m[1]);
    }
    return uniqueSorted(targets);
}

function unixAsmTargets(makefile) {
    const text = readText(makefile);
    const targets = [];
    const re = /^((?:crypto|providers|ssl)\/[^\s:]+\.(?:s|S)):/gm;
    let m;
    while ((m = re.exec(text)) !== null)
        targets.push(m[1]);
    return uniqueSorted(targets);
}

function uniqueSorted(a) {
    const seen = {};
    const out = [];
    for (const x of a) {
        if (!seen[x]) {
            seen[x] = true;
            out.push(x);
        }
    }
    out.sort();
    return out;
}

// --------------------------------------------------------------------------
// nmake (VC-*) makefile parsing
//
// The generated makefile is plain text and all generation rules are simple
// perl invocations.  Running them directly lets a Unix host produce the
// Windows assembly too; no MSVC toolchain is required.
// --------------------------------------------------------------------------

function parseNmake(makefile) {
    const lines = readText(makefile).split('\n');
    const vars = {};
    for (const line of lines) {
        const m = /^([A-Za-z_][A-Za-z0-9_]*)=(.*)$/.exec(line);
        if (m && !(m[1] in vars))
            vars[m[1]] = m[2].trim();
    }

    const rules = [];
    for (let i = 0; i < lines.length; i++) {
        const m = /^((?:include|crypto|providers|ssl)\/[^\s:]+\.(?:h|c|inc|asm|S)):\s*(.*)$/.exec(lines[i]);
        if (!m)
            continue;
        const recipe = recipeAfter(lines, i);
        if (recipe.length == 0)
            continue;
        rules.push({ target: m[1], deps: m[2], recipe: recipe });
    }
    return { vars: vars, rules: rules };
}

function expandNmakeVars(text, vars, depth) {
    depth = depth || 0;
    if (depth > 10)
        return text;
    return text.replace(/\$\(([A-Za-z0-9_]+)\)/g, function (all, name) {
        return expandNmakeVars(vars[name] || '', vars, depth + 1);
    });
}

function nmakeCommand(line, vars, target) {
    let cmd = line.trim();

    // @ is nmake's command-echo suppression, not part of the command.
    while (cmd.charAt(0) === '@')
        cmd = cmd.slice(1).trim();

    // cmd /C "set "ASM=nasm" & "<perl>" ..."
    const hadWrapper = /^cmd\s+\/C\s+"/i.test(cmd);
    cmd = cmd.replace(/^cmd\s+\/C\s+"set\s+"ASM=\$\(AS\)"\s*&\s*/i, '');
    if (hadWrapper) {
        cmd = cmd.replace(/^cmd\s+\/C\s+"/i, '');
        if (cmd.charAt(cmd.length - 1) === '"')
            cmd = cmd.slice(0, -1);
    }

    cmd = cmd.replace(/\$@/g, target);
    cmd = expandNmakeVars(cmd, vars, 0);

    // Commands generated for nmake spell some paths with backslashes (for
    // example "$(SRCDIR)\crypto\err\openssl.ec").  When those commands are
    // replayed under a Unix shell, a backslash inside double quotes is a
    // literal character and the path does not resolve.  Only path separators
    // between ordinary filename characters are rewritten; escape sequences
    // such as \" are left alone.
    if (process.platform !== 'win32')
        cmd = cmd.replace(/([A-Za-z0-9_./-])\\([A-Za-z0-9_.-])/g, '$1/$2');

    return cmd;
}

function isWindowsOnlyRecipeLine(line) {
    const l = line.trim().replace(/^@+/, '');
    return /^(if\s+exist|attrib\b|del\b|-del\b|erase\b|-erase\b|copy\b|move\b|mkdir\b|rmdir\b|type\b|echo\b|rem\b)/i.test(l);
}

function shellRun(cmd, cwd, env) {
    if (process.platform === 'win32')
        run('cmd', ['/C', cmd], { cwd: cwd, env: env });
    else
        run('bash', ['-c', cmd], { cwd: cwd, env: env });
}

function generateNmake(target, dir, env) {
    const parsed = parseNmake(path.join(dir, 'makefile'));

    // 1. generated headers and C sources
    for (const rule of parsed.rules) {
        if (!/\.(h|c|inc)$/.test(rule.target))
            continue;
        for (const line of rule.recipe) {
            if (isWindowsOnlyRecipeLine(line))
                continue;
            if (line.indexOf('$(CC)') !== -1)
                continue;
            shellRun(nmakeCommand(line, parsed.vars, rule.target), dir, env);
        }
    }

    // 2. assembly.  VC-WIN64A emits .asm directly, VC-WIN32 emits a .S that
    //    the MSVC build preprocesses into .asm.  VC-WIN64-ARM has no asm.
    for (const rule of parsed.rules) {
        if (!/\.(asm|S)$/.test(rule.target))
            continue;
        for (const line of rule.recipe) {
            if (isWindowsOnlyRecipeLine(line))
                continue;
            shellRun(nmakeCommand(line, parsed.vars, rule.target), dir, env);
        }
        if (/\.S$/.test(rule.target)) {
            const asm = rule.target.replace(/\.S$/, '.asm');
            preprocessAsm(path.join(dir, rule.target), path.join(dir, asm), env);
        }
    }
}

function preprocessAsm(src, dst, env) {
    if (process.platform === 'win32') {
        // Inside a developer prompt cl.exe behaves like the original build.
        shellRun('cl /EP /D__ASSEMBLER__ "' + src + '" > "' + dst + '"',
            path.dirname(src), env);
    } else {
        // Traditional cpp keeps the assembler spacing intact and only parses
        // a '#' in column 0, so pull indented directives out first.  __CET__
        // is a compiler builtin that cl does not define; undefine it so the
        // CET prologue is dropped like the MSVC build does.  Keep the .S
        // suffix so gcc treats the copy as assembler input.
        const moved = src + '.pp.S';
        fs.writeFileSync(moved, readText(src).replace(/^[ \t]+#/gm, '#'));
        run('gcc', ['-E', '-P', '-traditional-cpp', '-D__ASSEMBLER__',
            '-U__CET__', moved, '-o', dst], { env: env });
        fs.unlinkSync(moved);
    }
}

// --------------------------------------------------------------------------
// configure + generate one target
// --------------------------------------------------------------------------

function configureTarget(target, dir, env) {
    ensureDir(dir);
    const configArgs = [target.configure].concat(common_config);

    if (target.os === 'windows') {
        ensureNasm(env);
        run('perl', [path.join(SRC, 'Configure')].concat(configArgs),
            { cwd: dir, env: env });
    } else {
        run('bash', [path.join(SRC, 'config')].concat(configArgs),
            { cwd: dir, env: env });
    }
}

function generateUnix(target, dir, env) {
    const makefile = path.join(dir, 'Makefile');

    run('make', ['-s', 'build_generated'], { cwd: dir, env: env });

    const generated = unixGeneratedTargets(makefile);
    if (generated.length > 0)
        run('make', ['-s', '-j', JOBS].concat(generated), { cwd: dir, env: env });

    const asm = unixAsmTargets(makefile);
    if (asm.length > 0)
        run('make', ['-s', '-j', JOBS].concat(asm), { cwd: dir, env: env });
}

function makefileText(target, dir) {
    const p = target.os === 'windows' ? path.join(dir, 'makefile') : path.join(dir, 'Makefile');
    return readText(p);
}

function extractDefinitions(text) {
    let m = /implementations\/include +(-D.*) +\$\(LIB_CFLAGS\)/.exec(text);
    if (m)
        return m[1].replace(/\s+/g, ' ').trim();
    m = /-D(BS)?AES_ASM( +(-D\S*))+/.exec(text);
    return (m ? m[0] : '-DSTATIC_LEGACY').replace(/\s+/g, ' ').trim();
}

// --------------------------------------------------------------------------
// object -> source mapping
// --------------------------------------------------------------------------

function firstDependency(deps) {
    const noOrder = deps.split('|')[0].trim();
    if (!noOrder)
        return null;
    const words = noOrder.split(/\s+/);
    return words[0].replace(/^"|"$/g, '').replace(/\\/g, '/');
}

function resolveSource(target, dir, dep) {
    const abs = path.resolve(dir, dep);

    if (isUnder(abs, SRC)) {
        const rel = relUnix(SRC, abs);
        if (!/^(crypto|providers|ssl)\//.test(rel))
            return null;
        return 'src/' + rel;
    }

    // A file generated in the build tree.
    let rel = dep.replace(/^\.\//, '');
    if (!/^(crypto|providers|ssl)\//.test(rel))
        return null;

    if (/\.(c|h|inc)$/.test(rel))
        return 'src/' + rel;

    if (target.os === 'windows' && /\.S$/.test(rel))
        rel = rel.replace(/\.S$/, '.asm');

    return 'src/' + relUnix('.', path.dirname(rel)) +
        (path.dirname(rel) === '.' ? '' : '/') + 'gen/' + target.name + '/' +
        path.basename(rel);
}

function parseObjects(target, dir) {
    const text = makefileText(target, dir);
    const lines = joinContinuations(text);
    const deps = {};
    for (const line of lines) {
        const m = /^((?:crypto|providers|ssl)\/[^\s:]+\.(?:o|obj)):\s*(.*)$/.exec(line);
        if (!m)
            continue;
        const dep = firstDependency(m[2]);
        if (!dep)
            continue;
        const src = resolveSource(target, dir, dep);
        if (src)
            deps[src] = true;
    }
    return Object.keys(deps).sort();
}

function writeCmake(target, dir) {
    const text = makefileText(target, dir);
    const defs = extractDefinitions(text);
    const list = parseObjects(target, dir);

    const missing = list.filter(p => !fs.existsSync(path.join(ROOT, p)));
    if (missing.length > 0) {
        throw new Error('generated source list refers to missing files:\n  ' +
            missing.slice(0, 20).join('\n  ') +
            (missing.length > 20 ? '\n  ...' : ''));
    }

    let out = 'set(src_list\n' +
        list.map(p => '    ${PROJECT_SOURCE_DIR}/' + p).join('\n') +
        '\n)';
    if (defs)
        out += '\n\nadd_definitions(' + defs + ')\n';

    fs.mkdirSync(path.join(ROOT, 'cmake'), { recursive: true });
    fs.writeFileSync(path.join(ROOT, 'cmake', target.name + '.cmake'), out);
    return { count: list.length, defs: defs };
}

// --------------------------------------------------------------------------
// copy the snapshot
// --------------------------------------------------------------------------

function copySourceHeaders() {
    walkFiles(path.join(SRC, 'include'), function (file) {
        const rel = relUnix(path.join(SRC, 'include'), file);
        // include/crypto also holds shared .inc fragments (md32_common.inc).
        if (/\.h\.in$/.test(rel) || !/\.(h|H|def|inc)$/.test(rel))
            return;
        copyFile(file, path.join(ROOT, 'include', rel));
    });
}

function copySourceFiles() {
    for (const m of ['crypto', 'providers', 'ssl']) {
        walkFiles(path.join(SRC, m), function (file) {
            const rel = relUnix(path.join(SRC, m), file);
            // 4.1 has a few hand-written .S sources (for example the ppc64le
            // ML-DSA/ML-KEM kernels) that are compiled directly.
            if (!/\.(c|h|inc|s|S|asm)$/.test(rel))
                return;
            copyFile(file, path.join(ROOT, 'src', m, rel));
        });
    }
}

function copyGenerated(target, dir, seen_generated) {
    const roots = ['crypto', 'providers', 'ssl'];

    for (const m of roots) {
        walkFiles(path.join(dir, m), function (file) {
            const rel = relUnix(dir, file);
            const base = path.basename(rel);
            const outdir = path.dirname(rel);

            if (/\.c$/.test(base)) {
                // Generated C sources are platform independent.  Keep one
                // copy in the source layout so that quoted includes that are
                // relative to the original directory keep working.
                if (seen_generated[rel]) {
                    const old = seen_generated[rel];
                    const a = normalizeGenerated(readText(old.file));
                    const b = normalizeGenerated(readText(file));
                    if (a !== b) {
                        log('warning: generated C differs between targets: ' + rel +
                            ' (' + old.target + ' vs ' + target.name + '); keeping ' + old.target);
                        return;
                    }
                } else {
                    seen_generated[rel] = { target: target.name, file: file };
                    copyGeneratedText(file, path.join(ROOT, 'src', rel));
                }
            } else if (/\.inc$/.test(base)) {
                if (seen_generated[rel]) {
                    const old = seen_generated[rel];
                    const a = normalizeGenerated(readText(old.file));
                    const b = normalizeGenerated(readText(file));
                    if (a !== b) {
                        log('warning: generated include differs between targets: ' + rel +
                            ' (' + old.target + ' vs ' + target.name + '); keeping ' + old.target);
                        return;
                    }
                } else {
                    seen_generated[rel] = { target: target.name, file: file };
                    copyGeneratedText(file, path.join(ROOT, 'src', rel));
                }
            } else if (/\.h$/.test(base)) {
                // 4.1 generates a few headers next to the C sources
                // (crypto/asn1/charmap.h, crypto/bn/bn_prime.h, ...) and
                // includes them with quotes.  Keep them in the source layout.
                // providers/common/include is handled by
                // copyGeneratedHeaders(), and crypto/buildinf.h would shadow
                // the portable include/buildinf.h.
                if (rel.indexOf('providers/common/include/') === 0
                    || rel === 'crypto/buildinf.h')
                    return;
                if (seen_generated[rel]) {
                    const old = seen_generated[rel];
                    const a = normalizeGenerated(readText(old.file));
                    const b = normalizeGenerated(readText(file));
                    if (a !== b) {
                        log('warning: generated header differs between targets: ' + rel +
                            ' (' + old.target + ' vs ' + target.name + '); keeping ' + old.target);
                        return;
                    }
                } else {
                    seen_generated[rel] = { target: target.name, file: file };
                    copyGeneratedText(file, path.join(ROOT, 'src', rel));
                }
            } else if (/\.(s|S|asm)$/.test(base)) {
                if (target.os === 'windows' && /\.S$/.test(base))
                    return;  // the .asm output has already been generated
                if (target.os !== 'windows' && /\.asm$/.test(base))
                    return;
                copyFile(file, path.join(ROOT, 'src', outdir, 'gen',
                    target.name, base));
            }
        });
    }
}

function copyGeneratedHeaders(target, dir) {
    const sets = [
        { root: path.join(dir, 'include'), prefix: '' },
        { root: path.join(dir, 'providers', 'common', 'include'), prefix: '' }
    ];

    for (const set of sets) {
        walkFiles(set.root, function (file) {
            const rel = relUnix(set.root, file);
            if (!/\.(h|H)$/.test(rel))
                return;
            if (CONFIG_HEADERS.has(rel))
                return;  // written by writePortableHeaders()
            copyGeneratedText(file, path.join(ROOT, 'include', rel));
        });
    }
}

// --------------------------------------------------------------------------
// post-processing
// --------------------------------------------------------------------------

// The SM2 riscv64 perlasm emits zext.w, which requires the Zba extension.
// Older binutils (for example 2.34 on Ubuntu 20.04) reject it even though the
// rest of the file is plain RV64I.  Expanding it to two RV64I shifts keeps the
// snapshot buildable with the cross toolchains fibjs supports.
// The riscv64 AES perlasm tail-calls AES_set_encrypt_key with a direct jal.
// R_RISCV_JAL only reaches +/-1 MiB, which is not enough once the symbol lands
// in a large shared library, so emit the auipc+jalr call sequence instead.
function fixRiscv64Calls(text) {
    return text.replace(
        /^([ \t]*)jal([ \t]+)ra,([ \t]*)(?!(?:L\$|\.L|\d))([A-Za-z_.$][A-Za-z0-9_.$]*)[ \t]*$/gm,
        '$1call$2$3$4');
}

function fixRiscv64Asm() {
    let fixed = 0;

    walkFiles(path.join(ROOT, 'src'), function (file) {
        if (file.indexOf(path.join('gen', 'linux_riscv64')) === -1
            || !/\.(s|S)$/.test(file))
            return;
        let text = readText(file);
        let changed = false;

        const calls = fixRiscv64Calls(text);
        if (calls !== text) {
            text = calls;
            changed = true;
        }

        if (text.indexOf('zext.w') !== -1) {
            text = text.replace(
                /^(\s*)zext\.w\s+([A-Za-z0-9]+),\s*([A-Za-z0-9]+)\s*$/gm,
                '$1slli $2, $3, 32\n$1srli $2, $2, 32');
            changed = true;
        }

        // Vector SHA-512/SM3 read the vlenb CSR.  binutils 2.34 does not know
        // the symbolic name, but the CSR number is stable in RVV 1.0.
        const uses_vlenb = text.split('\n').some((line) =>
            /\bvlenb\b/.test(line.split('#')[0]));
        if (uses_vlenb && text.indexOf('vlenb, 0xC22') === -1) {
            text = '.equ vlenb, 0xC22\n' + text;
            changed = true;
        }

        if (!changed)
            return;
        fs.writeFileSync(file, text);
        fixed++;
    });

    if (fixed > 0)
        log('applied riscv64 toolchain compatibility fixes to ' + fixed + ' file(s)');
}

// --------------------------------------------------------------------------
// hand-maintained headers
// --------------------------------------------------------------------------

function installConfigTemplate(name) {
    const src = path.join(__dirname, 'config', name);
    const dst = name === 'buildinf.h'
        ? path.join(ROOT, 'include', name)
        : path.join(ROOT, 'include', 'crypto', name);
    copyFile(src, dst);
}

function writePortableHeaders() {
    installConfigTemplate('buildinf.h');

    // OpenSSL generates one configuration.h per target.  fibjs ships one for
    // all of them, so the platform dependent parts are made conditional.
    // Start from the header target's generated file, then patch it.
    const cfg = path.join(ROOT, 'include', 'openssl', 'configuration.h');
    if (!fs.existsSync(cfg)) {
        const generated = path.join(BUILD, header_target.name, 'include',
            'openssl', 'configuration.h');
        if (!fs.existsSync(generated))
            throw new Error('generated configuration.h not found: ' + generated);
        copyGeneratedText(generated, cfg);
    }
    let s = readText(cfg);

    if (s.indexOf('OPENSSL_SYS_MACOSX') === -1) {
        s = s.replace(/\n(# define OPENSSL_CONFIGURED_API)/,
            '\n#ifdef __APPLE__\n' +
            '# ifndef OPENSSL_SYS_MACOSX\n' +
            '#  define OPENSSL_SYS_MACOSX 1\n' +
            '# endif\n' +
            '#endif\n\n$1');
    }

    if (s.indexOf('OPENSSL_NO_AFALGENG') === -1) {
        s = s.replace(/(# define OPENSSL_CONFIGURED_API[^\n]*\n)/,
            '$1# ifndef OPENSSL_NO_AFALGENG\n' +
            '#  define OPENSSL_NO_AFALGENG\n' +
            '# endif\n');
    }

    const bn = '#if !defined(OPENSSL_SYS_UEFI)\n' +
        '#  ifdef _WIN64\n' +
        '#   define SIXTY_FOUR_BIT\n' +
        '#  elif defined(__i386__) || defined(_M_IX86) || defined(__arm__)\n' +
        '#   define BN_LLONG\n' +
        '#   define THIRTY_TWO_BIT\n' +
        '#  else\n' +
        '#   define SIXTY_FOUR_BIT_LONG\n' +
        '#  endif\n' +
        '#endif';
    const re = /#if !defined\(OPENSSL_SYS_UEFI\)[\s\S]*?#endif/;
    if (!re.test(s))
        throw new Error('cannot find the BN word size block in ' + cfg);
    s = s.replace(re, bn);
    fs.writeFileSync(cfg, s);

    installConfigTemplate('dso_conf.h');
}

// --------------------------------------------------------------------------
// patches
// --------------------------------------------------------------------------

function applyPatches() {
    if (NO_PATCH) {
        log('patches skipped (--no-patch)');
        return;
    }

    const series = path.join(ROOT, 'patches', 'series');
    if (!fs.existsSync(series)) {
        log('no patches/series, nothing to patch');
        return;
    }

    const list = readText(series)
        .split('\n')
        .map(s => s.trim())
        .filter(s => s && s.charAt(0) !== '#');

    for (const name of list) {
        const file = path.join(ROOT, 'patches', name);
        if (!fs.existsSync(file))
            throw new Error('patch listed in series is missing: ' + name);

        // The tree is rebuilt from scratch every run, but keep the script
        // usable after --skip-generation by accepting an already applied
        // patch.
        const reverse = cp.spawnSync('git',
            ['apply', '-p1', '--reverse', '--check', file],
            { cwd: VENDER, stdio: 'ignore' });
        if (reverse.status === 0) {
            log('patch already applied: ' + name);
            continue;
        }

        run('git', ['apply', '-p1', '--whitespace=nowarn', file],
            { cwd: VENDER });
        log('applied patch: ' + name);
    }
}

// --------------------------------------------------------------------------
// main
// --------------------------------------------------------------------------

function main() {
    if (!fs.existsSync(path.join(SRC, 'Configure')))
        throw new Error('OpenSSL source not found at ' + SRC +
            '\nsee tools/upgrade.md for how to download and extract it');

    log('OpenSSL ' + VERSION + ' source: ' + SRC);
    log('targets: ' + selected.map(t => t.name).join(', '));

    if (!SKIP_GENERATION) {
        for (const target of selected) {
            const dir = path.join(BUILD, target.name);
            const env = targetEnv(target);
            log('configure ' + target.name + ' (' + target.configure + ')');
            rmrf(dir);
            configureTarget(target, dir, env);

            log('generate ' + target.name);
            if (target.os === 'windows')
                generateNmake(target, dir, env);
            else
                generateUnix(target, dir, env);
        }
    }

    log('copy snapshot');
    rmrf(path.join(ROOT, 'include'));
    rmrf(path.join(ROOT, 'src'));
    rmrf(path.join(ROOT, 'cmake'));
    ensureDir(path.join(ROOT, 'include'));
    ensureDir(path.join(ROOT, 'src'));

    copySourceHeaders();
    copySourceFiles();

    const seen_generated = {};
    for (const target of selected) {
        const dir = path.join(BUILD, target.name);
        if (!fs.existsSync(dir))
            throw new Error('build directory missing for ' + target.name + ': ' + dir);
        copyGeneratedHeaders(target, dir);
        copyGenerated(target, dir, seen_generated);
    }

    fixRiscv64Asm();
    writePortableHeaders();
    applyPatches();

    log('write cmake lists');
    const summary = [];
    for (const target of selected) {
        const r = writeCmake(target, path.join(BUILD, target.name));
        summary.push('  ' + target.name + ': ' + r.count + ' sources');
    }
    log(summary.join('\n'));

    log('done');
}

try {
    main();
} catch (e) {
    console.error('gen.js: ' + e.message);
    process.exit(1);
}
