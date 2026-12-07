/* URL and URLSearchParams */
var _pass = 0, _fail = 0;
function ok(name, cond){ if(cond) _pass++; else { _fail++; console.log('FAIL: ' + name) } }
function eq(name, a, b){ ok(name + ' (' + a + ' vs ' + b + ')', a === b) }
function done(){ console.log((_fail ? 'FAILED ' : 'passed ') + _pass + ' checks, ' + _fail + ' failures') }

var u = new URL('https://example.com/a/b?x=1&y=2#frag');
eq('href', u.href, 'https://example.com/a/b?x=1&y=2#frag');
eq('protocol', u.protocol, 'https:');
eq('host', u.host, 'example.com');
eq('hostname', u.hostname, 'example.com');
eq('port is empty', u.port, '');
eq('pathname', u.pathname, '/a/b');
eq('search', u.search, '?x=1&y=2');
eq('hash', u.hash, '#frag');
eq('origin', u.origin, 'https://example.com');
eq('toString is href', String(u), 'https://example.com/a/b?x=1&y=2#frag');
eq('JSON', JSON.stringify(u), '"https://example.com/a/b?x=1&y=2#frag"');

var p = new URL('http://a.pk:8080/x/index.html');
eq('a port is kept', p.port, '8080');
eq('host includes the port', p.host, 'a.pk:8080');
eq('origin includes the port', p.origin, 'http://a.pk:8080');
eq('default https port is dropped', new URL('https://a.pk:443/').port, '');
eq('default http port is dropped', new URL('http://a.pk:80/').href, 'http://a.pk/');
eq('no path means /', new URL('https://a.pk').pathname, '/');

var c = new URL('https://user:pass@host.pk:9000/dir/file?q=1');
eq('username', c.username, 'user');
eq('password', c.password, 'pass');
eq('href with credentials', c.href, 'https://user:pass@host.pk:9000/dir/file?q=1');

var base = 'https://x.pk/_app/immutable/entry/start.js';
eq('relative file', new URL('chunk.js', base).href, 'https://x.pk/_app/immutable/entry/chunk.js');
eq('relative up one', new URL('../chunks/a.js', base).href, 'https://x.pk/_app/immutable/chunks/a.js');
eq('relative twice', new URL('../../other/b.js', base).href, 'https://x.pk/_app/other/b.js');
eq('absolute path', new URL('/root.js', base).href, 'https://x.pk/root.js');
eq('protocol relative', new URL('//cdn.pk/x.js', base).href, 'https://cdn.pk/x.js');
eq('dot segment in a path', new URL('https://x.pk/a/./b/../c').pathname, '/a/c');

var q = new URLSearchParams('a=1&b=2&a=3');
eq('get takes the first', q.get('a'), '1');
eq('getAll takes all', q.getAll('a').join(','), '1,3');
eq('has', q.has('b') + ',' + q.has('z'), 'true,false');
eq('missing key is null', String(q.get('z')), 'null');
eq('toString keeps the order', q.toString(), 'a=1&b=2&a=3');

q.append('c', '4');
eq('append', q.get('c'), '4');
q.set('a', '9');
eq('set replaces the first and drops the rest', q.toString(), 'a=9&b=2&c=4');
q.delete('b');
eq('delete', q.toString(), 'a=9&c=4');
q.append('b', '2');
q.sort();
eq('sort by key', q.toString(), 'a=9&b=2&c=4');

var sp = new URLSearchParams('q=hello world&e=a%26b');
eq('spaces decode', sp.get('q'), 'hello world');
eq('escapes decode', sp.get('e'), 'a&b');
eq('spaces encode as +', sp.toString(), 'q=hello+world&e=a%26b');

var seen = [];
q.forEach(function(v, k){ seen.push(k + '=' + v) });
eq('forEach in order', seen.join('|'), 'a=9|b=2|c=4');
eq('entries', q.entries().map(function(e){ return e[0] }).join(','), 'a,b,c');
eq('keys', q.keys().join(','), 'a,b,c');
eq('values', q.values().join(','), '9,2,4');

var fromUrl = new URL('https://x.pk/watch?id=42&lang=en');
eq('searchParams of a URL', fromUrl.searchParams.get('id'), '42');
eq('searchParams sees every value', fromUrl.searchParams.get('lang'), 'en');
eq('a URL without a query has empty params', new URL('https://x.pk/').searchParams.toString(), '');
eq('params built from pairs', new URLSearchParams([['a', '1'], ['b', '2']]).toString(), 'a=1&b=2');

done();
