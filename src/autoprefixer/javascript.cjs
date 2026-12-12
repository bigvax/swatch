const fs = require('node:fs/promises');
const path = require('node:path');
const { randomUUID } = require('node:crypto');

function inside(root, file) {
    const relative = path.relative(root, file);
    return relative !== '..' && !relative.startsWith('..' + path.sep) && !path.isAbsolute(relative);
}

async function existingFile(file) {
    const stat = await fs.lstat(file).catch(error => {
        if (error.code !== 'ENOENT') throw error;
    });
    if (stat && !stat.isFile()) throw new Error(`Ожидался обычный файл: ${file}`);
    return stat;
}

async function outputDirectory(root, directory) {
    // Check each existing directory before creating anything through a symbolic link.
    let parent = directory;
    while (true) {
        try {
            if (!inside(root, await fs.realpath(parent)))
                throw new Error(`Папка вывода находится за пределами проекта: ${directory}`);
            break;
        } catch (error) {
            if (error.code !== 'ENOENT' || parent === root) throw error;
            parent = path.dirname(parent);
        }
    }
    await fs.mkdir(directory, { recursive: true });
    const resolved = await fs.realpath(directory);
    if (!inside(root, resolved))
        throw new Error(`Папка вывода находится за пределами проекта: ${directory}`);
    return resolved;
}

async function build() {
    const [, , entry, output, minify, sourceMap] = process.argv;
    const root = await fs.realpath(process.cwd());
    const bundle = path.resolve(root, output);
    const map = bundle + '.map';
    const result = await require('esbuild').build({
        absWorkingDir: root,
        entryPoints: [path.resolve(root, entry)],
        outfile: bundle,
        bundle: true,
        minify: minify === '1',
        sourcemap: sourceMap === '1',
        write: false,
        metafile: true,
        logLevel: 'warning',
        color: false,
    });
    const key = file => process.platform === 'win32' ? path.normalize(file).toLowerCase() : file;
    const generated = result.outputFiles.map(file => ({ ...file, path: path.normalize(file.path) }));
    const isBundle = file => key(file.path) === key(bundle);
    if (generated.some(file => !isBundle(file) && key(file.path) !== key(map)))
        throw new Error('Сборка JavaScript создала дополнительные файлы. Перенеси импорты CSS в сборку стилей.');
    const directory = await outputDirectory(root, path.dirname(bundle));
    const inputs = new Set(await Promise.all(Object.keys(result.metafile.inputs).map(async input =>
        key(await fs.realpath(path.resolve(root, input))))));
    const staged = [];
    try {
        // Publish the linked map before the bundle that refers to it.
        for (const file of generated.sort((a, b) => Number(isBundle(a)) - Number(isBundle(b)))) {
            const target = path.join(directory, path.basename(file.path));
            if (inputs.has(key(target))) throw new Error(`Выходной файл совпадает с исходным: ${target}`);
            const stat = await existingFile(target);
            if (stat?.size === file.contents.length && Buffer.from(file.contents).equals(await fs.readFile(target)))
                continue;
            const temporary = path.join(directory, '.swatch-' + randomUUID());
            await fs.writeFile(temporary, file.contents, { flag: 'wx', mode: stat ? stat.mode & 0o777 : 0o666 });
            staged.push({ temporary, target });
        }
        for (const { temporary, target } of staged) await fs.rename(temporary, target);
    } finally {
        await Promise.all(staged.map(({ temporary }) => fs.rm(temporary, { force: true })));
    }
    console.log(staged.length ? `JavaScript обновлён: ${output}` : `JavaScript без изменений: ${output}`);
}

build().catch(error => {
    console.error(error.message);
    process.exitCode = 1;
});
