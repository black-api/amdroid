/* ES modules: scanning import/export, resolving specifiers, the cache and evaluation */
var _pass = 0, _fail = 0;
function ok(name, cond){ if(cond) _pass++; else { _fail++; console.log('FAIL: ' + name) } }
function eq(name, a, b){ ok(name + ' (' + a + ' vs ' + b + ')', a === b) }
function done(){ console.log((_fail ? 'FAILED ' : 'passed ') + _pass + ' checks, ' + _fail + ' failures') }

/* ---- scanning ---- */
var s = __moduleScan('import {a, b as c} from "./x.js";\nexport const d = 1;\nexport default 7;');
eq('one import found', s.imports, 1);
eq('its specifier', s.specs[0], './x.js');
eq('one exported name', s.exports, 1);
eq('the exported name', s.names[0], 'd');
eq('a default export is seen', s.default, true);
ok('the statements are gone from the body', s.body.indexOf('import') < 0 && s.body.indexOf('export') < 0);
ok('the rest of the body is kept', s.body.indexOf('const d = 1') >= 0);

var t = __moduleScan('export function hi(){ return 1 }\nexport class P {}\nexport let x = 2, y = 3;');
eq('a function, a class and two variables', t.exports, 4);
eq('their names', t.names.join(','), 'hi,P,x,y');
eq('no imports', t.imports, 0);

var r = __moduleScan('import * as ns from "../lib/all.js";\nexport {ns};');
eq('a namespace import', r.imports, 1);
eq('its specifier', r.specs[0], '../lib/all.js');
eq('its exported alias', r.names[0], 'ns');

/* ---- resolution ---- */
eq('a sibling', __moduleResolve('./x.js', 'https://h.pk/app/main.js'), 'https://h.pk/app/x.js');
eq('a parent directory', __moduleResolve('../lib/y.js', 'https://h.pk/app/sub/main.js'), 'https://h.pk/app/lib/y.js');
eq('two parents', __moduleResolve('../../z.js', 'https://h.pk/a/b/c.js'), 'https://h.pk/z.js');
eq('from the root', __moduleResolve('/root.js', 'https://h.pk/app/main.js'), 'https://h.pk/root.js');
eq('an absolute URL is left alone', __moduleResolve('https://cdn.pk/x.js', 'https://h.pk/app/main.js'), 'https://cdn.pk/x.js');
eq('a port is kept', __moduleResolve('./x.js', 'http://h.pk:8080/app/main.js'), 'http://h.pk:8080/app/x.js');

/* ---- evaluation ---- */
__moduleAdd('https://x.pk/a.js', 'export const a = 1; export default 42;');
__moduleAdd('https://x.pk/b.js', 'import {a} from "./a.js"; import d from "./a.js"; export const b = a + d;');
var b = __moduleLoad('https://x.pk/b.js');
eq('a named and a default import', b.b, 43);

var a = __moduleLoad('https://x.pk/a.js');
eq('the namespace holds the named export', a.a, 1);
eq('and the default', a.default, 42);

__moduleAdd('https://x.pk/deep/c.js', 'import {b} from "../b.js"; export const c = b * 2;');
eq('a dependency two levels down', __moduleLoad('https://x.pk/deep/c.js').c, 86);

__moduleAdd('https://x.pk/priv.js', 'const hidden = 5; export const shown = hidden * 2;');
eq('a module value', __moduleLoad('https://x.pk/priv.js').shown, 10);
eq('its top level is private', typeof hidden, 'undefined');

__moduleAdd('https://x.pk/alias.js', 'const one = 1; export {one as uno};');
eq('export {x as y}', __moduleLoad('https://x.pk/alias.js').uno, 1);

eq('the cache returns the same namespace', __moduleLoad('https://x.pk/a.js') === __moduleLoad('https://x.pk/a.js'), true);
eq('an unknown module is undefined', typeof __moduleLoad('https://x.pk/nope.js'), 'undefined');

done();
