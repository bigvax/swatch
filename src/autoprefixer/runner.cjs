'use strict';

const fs = require('node:fs');

function processor(config) {
    const autoprefixer = require('autoprefixer');
    const browserslist = require('browserslist');
    const postcss = require('postcss');
    const options = config === null || typeof config === 'boolean' ? {} : config;
    if (typeof options !== 'object' || Array.isArray(options)) {
        throw new Error('autoprefixer должен быть объектом или логическим значением.');
    }

    const { browsers = [], flexbox = true, grid = false, remove = true } = options;
    if (!Array.isArray(browsers) || browsers.some(query => typeof query !== 'string' || !query.trim())) {
        throw new Error('autoprefixer.browsers должен быть списком непустых запросов Browserslist.');
    }
    if (typeof flexbox !== 'boolean' && flexbox !== 'no-2009') {
        throw new Error('autoprefixer.flexbox должен быть true, false или "no-2009".');
    }
    if (grid !== false && grid !== true && grid !== 'autoplace' && grid !== 'no-autoplace') {
        throw new Error('autoprefixer.grid должен быть false, "autoplace" или "no-autoplace".');
    }
    if (typeof remove !== 'boolean') {
        throw new Error('autoprefixer.remove должен быть true или false.');
    }

    const queries = browsers.length ? browsers : ['defaults'];
    const targets = browserslist(queries);
    return postcss([autoprefixer({
        overrideBrowserslist: targets,
        cascade: false,
        flexbox,
        grid: grid === true ? 'no-autoplace' : grid,
        remove
    })]);
}

async function main([mode, config, cssPath, mapPath]) {
    const pipeline = processor(JSON.parse(config));
    if (mode === 'check') {
        return;
    }
    if (mode !== 'transform' || !cssPath) {
        throw new Error('Не указан файл CSS.');
    }

    const css = fs.readFileSync(cssPath, 'utf8');
    const annotation = mapPath && /\/\*# sourceMappingURL=[^\r\n]*?\*\/\s*$/.exec(css);
    if (mapPath && !annotation) {
        throw new Error('В CSS отсутствует ссылка на карту Sass.');
    }
    const map = mapPath ? {
        prev: fs.readFileSync(mapPath, 'utf8'),
        inline: false,
        annotation: false,
        sourcesContent: false
    } : false;
    const result = await pipeline.process(annotation ? css.slice(0, annotation.index) : css,
        { from: cssPath, to: cssPath, map });

    for (const warning of result.warnings()) {
        console.error(warning.toString());
    }
    if (mapPath) {
        fs.writeFileSync(mapPath, result.map.toString());
    }
    fs.writeFileSync(cssPath, result.css + (annotation ? annotation[0] : ''));
}

main(process.argv.slice(2)).catch(error => {
    console.error(`Autoprefixer: ${error.message}`);
    process.exitCode = 1;
});
