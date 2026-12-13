'use strict';
const fs = require('node:fs/promises');
const path = require('node:path');
const {createHash, randomUUID} = require('node:crypto');
const sharp = require('sharp');
const hash = data => createHash('sha256').update(data).digest('hex');
const key = s => process.platform === 'win32' ? s.toLowerCase() : s;

async function stat(file) {
    try { return await fs.lstat(file); }
    catch (e) { if (e.code !== 'ENOENT') throw e; }
}

async function directory(dir, relative, create) {
    for (const name of relative.split('/')) {
        if (!name || name === '.' || name === '..' || /[:\\]/.test(name))
            throw Error('Недопустимый путь: ' + relative);
        dir = path.join(dir, name);
        if (create && !await stat(dir)) await fs.mkdir(dir);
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

function resultName(rel, suffix, small, rule) {
    const prefix = rel.slice(0, rel.lastIndexOf('/') + 1);
    const stem = rel.slice(prefix.length, -path.extname(rel).length);
    return prefix + changeCase(stem, rule.name, rule) + (small ? '-thumb.' : '.') +
        changeCase(suffix.slice(1), rule.extension, rule);
}

// Derive candidates from current sources, never use a cached filename as a path.
async function pruneCopies(dest, input, plans, state) {
    let removed = 0;
    for (const {rel, small, format, rule} of plans.values()) {
        if (small || format !== 'original') continue;
        const ext = path.extname(rel);
        const candidates = [resultName(rel, ext, true, rule)];
        for (const suffix of ['.webp', '.avif']) {
            if (ext.toLowerCase() === suffix) continue;
            candidates.push(resultName(rel, suffix, false, rule), resultName(rel, suffix, true, rule));
        }
        for (const name of candidates) {
            const id = key(name);
            const prev = state.get(id);
            if (plans.has(id) || prev?.rel !== rel || prev.input !== input) continue;
            const folder = path.posix.dirname(name);
            if (folder !== '.') await directory(dest, folder, false);
            const file = path.join(dest, name);
            const info = await stat(file);
            if (!info) { state.delete(id); continue; }
            if (!info.isFile() || hash(await fs.readFile(file)) !== prev.digest) {
                console.log('Оставлен изменённый файл: ' + name);
                continue;
            }
            await fs.unlink(file);
            state.delete(id);
            console.log('Удалена устаревшая копия: ' + name);
            removed++;
        }
    }
    return removed;
}

async function main(options) {
    const {input, output, convertFolders = {}, caseFolders = {}, quality = 82, width = 0, height = 0,
           thumbnail = 0, exclude = []} = options;
    const root = await fs.realpath('.');
    const src = await directory(root, input, false);
    const dest = await directory(root, output, true);
    if (key(src) === key(dest) || key(src).startsWith(key(dest) + path.sep) ||
        key(dest).startsWith(key(src) + path.sep)) throw Error('Папки изображений пересекаются.');
    const manifest = path.join(root, '.swatch-images-' + hash(key(output)).slice(0,16) + '.json');
    const old = await stat(manifest);
    if (old && !old.isFile()) throw Error('Ожидался файл кэша: ' + manifest);
    const state = new Map(old ? Object.entries(JSON.parse(await fs.readFile(manifest, 'utf8'))) : []);
    const plans = new Map();
    const ignored = exclude.map(s => key(s.replace(/\/+$/, '')));
    async function scan(dir, prefix) {
        for (const entry of await fs.readdir(dir, {withFileTypes: true})) {
            const rel = prefix + entry.name;
            if (entry.name.startsWith('.') || entry.name === 'node_modules' ||
                ignored.some(p => key(rel) === p || key(rel).startsWith(p + '/'))) continue;
            if (entry.isDirectory()) { await scan(path.join(dir, entry.name), rel + '/'); continue; }
            if (!entry.isFile() || !/\.(jpe?g|png|gif|webp|avif)$/i.test(rel)) continue;
            const ext = path.extname(rel);
            const folder = prefix ? input + '/' + prefix.slice(0, -1) : input;
            const rule = Object.hasOwn(caseFolders, folder) ? caseFolders[folder] : {};
            const extra = Object.hasOwn(convertFolders, folder) ? convertFolders[folder] : null;
            const formats = new Map([[ext, 'original']]);
            if (['webp', 'webp-lossless', 'avif'].includes(extra)) {
                const suffix = extra === 'avif' ? '.avif' : '.webp';
                if (ext.toLowerCase() !== suffix) formats.set(suffix, extra);
            }
            for (const [suffix, format] of formats) {
                for (const small of thumbnail ? [false, true] : [false]) {
                    const name = resultName(rel, suffix, small, rule);
                    const id = key(name);
                    if (plans.has(id)) throw Error('Несколько исходников для ' + name);
                    plans.set(id, {rel, name, small, format, rule});
                }
            }
        }
    }
    await scan(src, '');
    let done = 0, skipped = 0, failed = 0;
    for (const [id, {rel, name, small, format, rule}] of plans) {
        try {
            const folder = path.posix.dirname(name);
            if (folder !== '.') await directory(dest, folder, true);
            const target = path.join(dest, name);
            const info = await stat(target);
            const prev = state.get(id);
            if (info && (!info.isFile() || prev?.rel !== rel || prev.digest !== hash(await fs.readFile(target))))
                throw Error('Файл уже существует или изменён вручную: ' + name);
            const data = await fs.readFile(path.join(src, rel));
            const w = small ? thumbnail : width, h = small ? thumbnail : height;
            const signature = hash(JSON.stringify([hash(data), format, quality, w, h, sharp.versions.sharp]));
            if (info && prev.signature === signature && (prev.name === name || (!prev.name && !Object.keys(rule).length))) { skipped++; continue; }
            const image = sharp(data, {animated: true, limitInputPixels: 100000000});
            const meta = await image.metadata();
            const type = format === 'original' ? path.extname(rel).slice(1).toLowerCase().replace(/^jpg$/, 'jpeg') : format === 'webp-lossless' ? 'webp' : format;
            const original = path.extname(rel).slice(1).toLowerCase().replace(/^jpg$/, 'jpeg');
            if (original === 'avif' ? meta.format !== 'heif' || meta.compression !== 'av1' : meta.format !== original)
                throw Error('Содержимое файла не соответствует расширению');
            if (meta.pages > 1 && !['webp','gif'].includes(type)) throw Error('Для анимации выбери WebP или GIF');
            if (!(meta.pages > 1)) image.rotate();
            if (w || h) image.resize(w || null, h || null, {fit: 'inside', withoutEnlargement: true});
            if (type === 'png') image.png({compressionLevel: 9});
            else if (type === 'gif') image.gif();
            else if (format === 'webp-lossless') image.webp({lossless: true});
            else image[type]({quality});
            const result = await image.toBuffer();
            if (info && hash(await fs.readFile(target)) !== prev.digest)
                throw Error('Файл изменён во время сборки: ' + name);
            await write(target, result, !!info);
            state.set(id, {input, rel, name, signature, digest: hash(result)});
            done++;
        } catch (e) {
            failed++;
            console.error(rel + ': ' + e.message);
        }
    }
    if (done) await write(manifest, JSON.stringify(Object.fromEntries(state)), !!old);
    if (!failed && options.removeStale === true) {
        const count = state.size;
        const removed = await pruneCopies(dest, input, plans, state);
        if (state.size !== count) await write(manifest, JSON.stringify(Object.fromEntries(state)), true);
        console.log('Удалено устаревших копий: ' + removed);
    }
    console.log('Изображения. Обработано: ' + done + ', без изменений: ' + skipped + ', ошибок: ' + failed);
    if (failed) process.exitCode = 1;
}
main(JSON.parse(process.argv[2])).catch(e => { console.error(e.message); process.exitCode = 1; });
