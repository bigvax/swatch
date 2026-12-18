'use strict';
const fs = require('node:fs/promises');
const path = require('node:path');
const {createHash, randomUUID} = require('node:crypto');
const os = require('node:os');
const hash = data => createHash('sha256').update(data).digest('hex');
const key = s => process.platform === 'win32' ? s.toLowerCase() : s;

async function stat(file) {
    try { return await fs.lstat(file); }
    catch (e) { if (e.code !== 'ENOENT') throw e; }
}

async function directory(dir, relative, create, optional = false) {
    for (const name of relative.split('/')) {
        if (!name || name === '.' || name === '..' || /[:\\]/.test(name))
            throw Error('Недопустимый путь: ' + relative);
        dir = path.join(dir, name);
        if (!await stat(dir)) {
            if (create) await fs.mkdir(dir);
            else if (optional) continue;
        }
        if (!(await stat(dir))?.isDirectory()) throw Error('Недоступная папка или ссылка: ' + dir);
    }
    return dir;
}

async function write(file, data, replace) {
    const tmp = path.join(path.dirname(file), '.swatch-' + randomUUID());
    try {
        await fs.writeFile(tmp, data, {flag: 'wx'});
        if (replace) await fs.rename(tmp, file);
        else await fs.link(tmp, file);
    } finally { await fs.rm(tmp, {force: true}); }
}

// Ownership records are persistent user state, not disposable image caches.
const legacyName = /^\.swatch-images-[0-9a-f]{16}\.json$/;
function stateDirectory(root) {
    const env = process.platform === 'win32' ? process.env.LOCALAPPDATA : process.env.XDG_STATE_HOME;
    const base = env && path.isAbsolute(env) ? env : process.platform === 'win32'
        ? path.join(os.homedir(), 'AppData', 'Local') : path.join(os.homedir(), '.local', 'state');
    return path.join(base, process.platform === 'win32' ? 'Swatch' : 'swatch', 'images', hash(key(root)));
}

async function readManifest(file) {
    const info = await stat(file);
    if (!info) return;
    if (!info.isFile()) throw Error('Ожидался обычный файл состояния: ' + file);
    let bytes;
    try { bytes = await fs.readFile(file); }
    catch (e) { if (e.code === 'ENOENT') return; throw e; }
    const data = JSON.parse(bytes.toString('utf8'));
    if (!data || typeof data !== 'object' || Array.isArray(data) ||
        Object.values(data).some(entry => !entry || typeof entry !== 'object' ||
            typeof entry.input !== 'string' || typeof entry.rel !== 'string' ||
            !/^[0-9a-f]{64}$/.test(entry.signature) || !/^[0-9a-f]{64}$/.test(entry.digest)))
        throw Error('Некорректный файл состояния: ' + file);
    return {bytes, data};
}

async function migrateOne(root, name) {
    const source = path.join(root, name);
    const target = path.join(stateDirectory(root), name);
    const legacy = await readManifest(source);
    if (!legacy) return;
    await fs.mkdir(path.dirname(target), {recursive: true, mode: 0o700});
    if (!await stat(target)) {
        try { await write(target, legacy.bytes, false); }
        catch (e) { if (e.code !== 'EEXIST') throw e; }
    }
    if (!(await readManifest(target))?.bytes.equals(legacy.bytes))
        throw Error('Конфликт файлов состояния: ' + source + ' → ' + target);
    const current = await readManifest(source);
    if (!current) return;
    if (!current.bytes.equals(legacy.bytes)) throw Error('Файл состояния изменился: ' + source);
    try { await fs.unlink(source); }
    catch (e) { if (e.code === 'ENOENT') return; throw e; }
    console.log('Перенесён файл состояния изображений: ' + name);
}

async function migrate(root) {
    let ok = true;
    for (const name of await fs.readdir(root)) {
        if (!legacyName.test(name)) continue;
        try { await migrateOne(root, name); }
        catch (e) { console.error(name + ': ' + e.message); ok = false; }
    }
    return ok;
}

function changeCase(value, mode, rule) {
    if (!mode || mode === 'keep' ||
        (rule.skipMixed && value !== value.toLowerCase() && value !== value.toUpperCase())) return value;
    if (mode === 'upper') return value.toUpperCase();
    if (mode === 'lower') return value.toLowerCase();
    const separators = rule.separators ?? ' -_.';
    let result = '', start = true;
    for (const letter of value.toLowerCase()) {
        result += start ? letter.toUpperCase() : letter;
        start = mode === 'words' && separators.includes(letter);
    }
    return result;
}

function validSuffix(value) {
    return typeof value === 'string' && /^[-_\p{L}\p{N}]{1,40}$/u.test(value);
}

function thumbnailRules(options) {
    const rules = options.thumbnails ?? (options.thumbnail ? [{size: options.thumbnail, suffix: '-thumb'}] : []);
    const used = new Set();
    for (const {size, suffix} of rules) {
        if (!Number.isInteger(size) || size < 1 || size > 16384 || !validSuffix(suffix) ||
            used.has(suffix.toLowerCase())) throw Error('Проверь размеры и суффиксы миниатюр.');
        used.add(suffix.toLowerCase());
    }
    return rules;
}

// Keep public IDs, viewBox, CSS, scripts, metadata, geometry and text intact.
function optimizeVector(data) {
    const xml = new TextDecoder('utf-8', {fatal: true}).decode(data);
    if (/<!DOCTYPE|<!ENTITY/i.test(xml)) throw Error('SVG с DTD не поддерживается');
    const result = require('svgo').optimize(xml, {plugins: [
        {name: 'checkRoot', fn: () => ({root: {enter(node) {
            const elements = node.children.filter(n => n.type === 'element');
            if (elements.length !== 1 || elements[0].name !== 'svg') throw Error('Ожидался документ SVG');
        }}})},
        {name: 'removeComments', params: {preservePatterns: [/^!/, /copyright|license|лиценз|©/i]}}
    ]});
    const output = Buffer.from(result.data);
    return output.length < data.length ? output : data;
}

function resultName(rel, suffix, tag, rule) {
    const prefix = rel.slice(0, rel.lastIndexOf('/') + 1);
    const stem = rel.slice(prefix.length, -path.extname(rel).length);
    return prefix + changeCase(stem, rule.name, rule) + tag + '.' +
        changeCase(suffix.slice(1), rule.extension, rule);
}

// Only accept names obtainable from this source, in the same directory.
// Never pass a manifest key to unlink. Match an actual directory entry instead.
function candidate(rel, name, tag) {
    if (path.posix.dirname(rel) !== path.posix.dirname(name)) return;
    const src = path.posix.parse(rel), dst = path.posix.parse(name);
    const ext = src.ext.toLowerCase(), suffix = dst.ext.toLowerCase();
    if (suffix !== ext && !['.webp', '.avif'].includes(suffix)) return;
    const fold = value => value.toUpperCase().toLowerCase();
    if (fold(src.name) === fold(dst.name)) return {tag: '', suffix: suffix === ext ? src.ext : suffix};
    if (validSuffix(tag) && fold(src.name + tag) === fold(dst.name))
        return {tag, suffix: suffix === ext ? src.ext : suffix};
}

async function pruneCopies({src, dest, options, plans, state, ignored, sources, preview, report}) {
    const {input} = options;
    const removeStale = options.removeStale === true;
    const removeRenamed = options.removeRenamed === true;
    const removeMissing = options.removeMissing === true;
    let removed = 0;
    const folders = new Map();
    for (const [id, prev] of state) {
        if (plans.has(id) || prev?.input !== input || typeof prev.rel !== 'string') continue;
        const {rel} = prev;
        if (!/\.(jpe?g|png|gif|webp|avif|svg)$/i.test(rel) || ignored(rel) ||
            rel.split('/').some(part => !part || part.startsWith('.') || part === 'node_modules' || /[:\\]/.test(part))) continue;
        if (/\.svg$/i.test(rel) && !options.optimizeSvg) continue;
        const source = sources.get(rel);
        if (!source && !removeMissing) continue;
        const dir = path.posix.dirname(rel);
        if (!source) {
            // Missing folder or symlink can indicate a disconnected drive. Keep its outputs.
            if (dir !== '.') {
                try { await directory(src, dir, false); } catch { continue; }
            }
            if (await stat(path.join(src, rel))) continue;
        }
        if (!folders.has(dir)) {
            const folder = dir === '.' ? dest : await directory(dest, dir, false, true);
            const entries = new Map();
            if (await stat(folder)) {
                for (const entry of await fs.readdir(folder, {withFileTypes: true})) {
                    if (!entry.isFile()) continue;
                    const name = path.posix.join(dir, entry.name);
                    entries.set(key(name), name);
                }
            }
            folders.set(dir, entries);
        }
        const name = folders.get(dir).get(id);
        if (!name || (prev.name && prev.name !== name)) continue;
        const match = candidate(rel, name, prev.tag ?? '-thumb');
        if (!match) continue;
        const primary = !match.tag && match.suffix === path.extname(rel);
        let reason;
        if (!source) {
            if (primary) continue;
            reason = 'Исходник удалён';
        } else if (key(resultName(rel, match.suffix, match.tag, source.rule)) !== id) {
            if (!removeRenamed) continue;
            reason = 'Смена регистра';
        } else {
            if (!removeStale || primary) continue;
            reason = 'Копия устарела';
        }
        const file = path.join(dest, name);
        if (!(await stat(file))?.isFile() || hash(await fs.readFile(file)) !== prev.digest) {
            report('Сохранить', name, 'Изменён вручную');
            if (!preview) console.log('Оставлен изменённый файл: ' + name);
            continue;
        }
        report('Удалить', name, reason);
        if (!preview) {
            await fs.unlink(file);
            state.delete(id);
            console.log('Удалена устаревшая копия: ' + name);
        }
        removed++;
    }
    return removed;
}

async function main(options, preview) {
    const sharp = require('sharp');
    const report = (action, name, reason) => {
        if (preview) console.log(JSON.stringify([action, name, reason]));
    };
    const {input, output, convertFolders = {}, caseFolders = {}, quality = 82, width = 0, height = 0,
           optimizeSvg = false, exclude = []} = options;
    const thumbs = thumbnailRules(options);
    const root = await fs.realpath('.');
    const src = await directory(root, input, false);
    const dest = await directory(root, output, false, true);
    if (key(src) === key(dest) || key(src).startsWith(key(dest) + path.sep) ||
        key(dest).startsWith(key(src) + path.sep)) throw Error('Папки изображений пересекаются.');
    const name = '.swatch-images-' + hash(key(output)).slice(0,16) + '.json';
    const manifest = path.join(stateDirectory(root), name);
    if (!preview) {
        await migrate(root);
        // Fail closed if the active output's old record could not be moved.
        if (await stat(path.join(root, name))) throw Error('Не удалось перенести файл состояния: ' + name);
        await fs.mkdir(path.dirname(manifest), {recursive: true, mode: 0o700});
    }
    const legacy = preview ? await readManifest(path.join(root, name)) : undefined;
    const old = await readManifest(manifest);
    if (old && legacy && !old.bytes.equals(legacy.bytes))
        throw Error('Конфликт файлов состояния: ' + name);
    const state = new Map(Object.entries((old ?? legacy)?.data ?? {}));
    const plans = new Map();
    const sources = new Map();
    const excluded = exclude.map(s => key(s.replace(/\/+$/, '')));
    const ignored = rel => excluded.some(p => key(rel) === p || key(rel).startsWith(p + '/'));
    async function scan(dir, prefix) {
        for (const entry of await fs.readdir(dir, {withFileTypes: true})) {
            const rel = prefix + entry.name;
            if (entry.name.startsWith('.') || entry.name === 'node_modules' ||
                ignored(rel)) continue;
            if (entry.isDirectory()) { await scan(path.join(dir, entry.name), rel + '/'); continue; }
            if (!entry.isFile() || !/\.(jpe?g|png|gif|webp|avif|svg)$/i.test(rel)) continue;
            const ext = path.extname(rel);
            const vector = ext.toLowerCase() === '.svg';
            if (vector && !optimizeSvg) continue;
            const folder = prefix ? input + '/' + prefix.slice(0, -1) : input;
            const rule = Object.hasOwn(caseFolders, folder) ? caseFolders[folder] : {};
            sources.set(rel, {rule});
            const extra = Object.hasOwn(convertFolders, folder) ? convertFolders[folder] : null;
            const formats = new Map([[ext, vector ? 'svg' : 'original']]);
            if (!vector && ['webp', 'webp-lossless', 'avif'].includes(extra)) {
                const suffix = extra === 'avif' ? '.avif' : '.webp';
                if (ext.toLowerCase() !== suffix) formats.set(suffix, extra);
            }
            for (const [suffix, format] of formats) {
                for (const {size, suffix: tag} of [{size: 0, suffix: ''}, ...(vector ? [] : thumbs)]) {
                    const name = resultName(rel, suffix, tag, rule);
                    const id = key(name);
                    if (plans.has(id)) throw Error('Несколько исходников для ' + name);
                    plans.set(id, {rel, name, tag, size, format, rule});
                }
            }
        }
    }
    await scan(src, '');
    if (!preview) await directory(root, output, true);
    let done = 0, skipped = 0, failed = 0;
    for (const [id, {rel, name, tag, size, format, rule}] of plans) {
        try {
            const folder = path.posix.dirname(name);
            if (folder !== '.') await directory(dest, folder, !preview, preview);
            const target = path.join(dest, name);
            const info = await stat(target);
            const prev = state.get(id);
            if (info && (!info.isFile() || prev?.input !== input || prev.rel !== rel || prev.digest !== hash(await fs.readFile(target))))
                throw Error('Файл уже существует или изменён вручную: ' + name);
            const data = await fs.readFile(path.join(src, rel));
            const w = size || width, h = size || height;
            const signature = format === 'svg' ? hash('svg-v1:' + hash(data)) :
                hash(JSON.stringify([hash(data), format, quality, w, h, sharp.versions.sharp]));
            if (info && prev.signature === signature && (prev.name === name || (!prev.name && !Object.keys(rule).length))) { skipped++; continue; }
            let result;
            if (format === 'svg') {
                result = optimizeVector(data);
                if (preview) {
                    report(info ? 'Обновить' : 'Создать', name, rel);
                    continue;
                }
            } else {
                const image = sharp(data, {animated: true, limitInputPixels: 100000000});
                const meta = await image.metadata();
                const type = format === 'original' ? path.extname(rel).slice(1).toLowerCase().replace(/^jpg$/, 'jpeg') : format === 'webp-lossless' ? 'webp' : format;
                const original = path.extname(rel).slice(1).toLowerCase().replace(/^jpg$/, 'jpeg');
                if (original === 'avif' ? meta.format !== 'heif' || meta.compression !== 'av1' : meta.format !== original)
                    throw Error('Содержимое файла не соответствует расширению');
                if (meta.pages > 1 && !['webp','gif'].includes(type)) throw Error('Для анимации выбери WebP или GIF');
                if (preview) {
                    report(info ? 'Обновить' : 'Создать', name, rel);
                    continue;
                }
                if (!(meta.pages > 1)) image.rotate();
                if (w || h) image.resize(w || null, h || null, {fit: 'inside', withoutEnlargement: true});
                if (type === 'png') image.png({compressionLevel: 9});
                else if (type === 'gif') image.gif();
                else if (format === 'webp-lossless') image.webp({lossless: true});
                else image[type]({quality});
                result = await image.toBuffer();
            }
            if (info && hash(await fs.readFile(target)) !== prev.digest)
                throw Error('Файл изменён во время сборки: ' + name);
            await write(target, result, !!info);
            state.set(id, {input, rel, name, tag, signature, digest: hash(result)});
            done++;
        } catch (e) {
            failed++;
            if (preview) report('Ошибка', name, e.message);
            else console.error(rel + ': ' + e.message);
        }
    }
    if (done) await write(manifest, JSON.stringify(Object.fromEntries(state)), !!old);
    if (!failed && (options.removeStale === true || options.removeRenamed === true || options.removeMissing === true)) {
        const count = state.size;
        const removed = await pruneCopies({src, dest, options, plans, state, ignored, sources, preview, report});
        if (state.size !== count) await write(manifest, JSON.stringify(Object.fromEntries(state)), true);
        if (!preview) console.log('Удалено устаревших копий: ' + removed);
    }
    if (preview) return;
    console.log('Изображения. Обработано: ' + done + ', без изменений: ' + skipped + ', ошибок: ' + failed);
    if (failed) process.exitCode = 1;
}
async function run() {
    if (process.argv[2] === '--migrate') {
        if (!await migrate(await fs.realpath('.'))) process.exitCode = 1;
        return;
    }
    const preview = process.argv[2] === '--preview';
    const data = preview ? require('node:fs').readFileSync(0, 'utf8') : process.argv[2];
    await main(JSON.parse(data), preview);
}
run().catch(e => { console.error(e.message); process.exitCode = 1; });
