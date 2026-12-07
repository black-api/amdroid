/* ES2023: toSorted, toReversed, toSpliced, with, and Object.groupBy */
var _pass = 0, _fail = 0;
function ok(name, cond){ if(cond) _pass++; else { _fail++; console.log('FAIL: ' + name) } }
function eq(name, a, b){ ok(name + ' (' + a + ' vs ' + b + ')', a === b) }
function done(){ console.log((_fail ? 'FAILED ' : 'passed ') + _pass + ' checks, ' + _fail + ' failures') }

var a = [3, 1, 2];

eq('toSorted sorts', a.toSorted().join(','), '1,2,3');
eq('toSorted leaves the original', a.join(','), '3,1,2');
eq('toSorted takes a comparator', a.toSorted(function(x, y){ return y - x }).join(','), '3,2,1');
eq('toSorted with holes and numbers', [10, 9].toSorted().join(','), '10,9');

eq('toReversed reverses', a.toReversed().join(','), '2,1,3');
eq('toReversed leaves the original', a.join(','), '3,1,2');

eq('toSpliced removes', a.toSpliced(1, 1).join(','), '3,2');
eq('toSpliced inserts', a.toSpliced(0, 0, 9).join(','), '9,3,1,2');
eq('toSpliced leaves the original', a.join(','), '3,1,2');

eq('with replaces', a.with(1, 7).join(','), '3,7,2');
eq('with counts from the end', a.with(-1, 8).join(','), '3,1,8');
eq('with leaves the original', a.join(','), '3,1,2');

var words = ['one', 'two', 'three', 'four', 'five'];
var g = Object.groupBy(words, function(w){ return w.length });
eq('groupBy groups by the key', g['4'].join(','), 'four,five');
eq('groupBy keeps the order', g['3'].join(','), 'one,two');
eq('groupBy only has the keys it saw', Object.keys(g).join(','), '3,5,4');
eq('groupBy with a 5 letter word', g['5'].join(','), 'three');

var byParity = Object.groupBy([1, 2, 3, 4], function(n){ return n % 2 ? 'odd' : 'even' });
eq('groupBy with a computed key', byParity['odd'].join(',') + '|' + byParity['even'].join(','), '1,3|2,4');

done();
