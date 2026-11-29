// The big update's page, made from its own list so it never disagrees with it: the counts and the bar at the top, a
// map of the areas (a tile each, one of the ocarina's holes per item: filled = done, half = in progress, empty =
// planned), each area's head kept in view beside its list, and the items shown by their titles, each opening to its
// text. Without this file the page is the whole list, every text open.
(function () {
  'use strict';
  function state(li) { return li.classList.contains('d') ? 'd' : li.classList.contains('n') ? 'n' : 'p'; }
  function holes(list) {
    var row = document.createElement('span');
    row.className = 'dots';
    row.setAttribute('aria-hidden', 'true');
    list.slice().sort(function (a, b) { return 'dnp'.indexOf(a) - 'dnp'.indexOf(b); })   // done first, as progress
        .forEach(function (s) { var i = document.createElement('i'); i.className = s; row.appendChild(i); });
    return row;
  }
  function counted(c, all) {
    return c.d + ' of ' + all + ' done' + (c.n ? ' · ' + c.n + ' in progress' : '') + (c.p ? ' · ' + c.p + ' planned' : '');
  }

  // ---- the counts and the bar at the top
  var every = Array.prototype.slice.call(document.querySelectorAll('.items li')), n = {d: 0, n: 0, p: 0};
  every.forEach(function (li) { n[state(li)]++; });
  ['d', 'n', 'p'].forEach(function (k) { var e = document.getElementById('n-' + k); if (e) e.textContent = n[k]; });
  if (every.length) {
    var bd = document.getElementById('b-d'), bn = document.getElementById('b-n');
    if (bd) bd.style.width = (100 * n.d / every.length) + '%';
    if (bn) bn.style.width = (100 * n.n / every.length) + '%';
  }

  // ---- each area: its head (name, holes, counts) beside its list, its tile on the map, its items folded
  var host = document.querySelector('.areas');
  if (!host) return;
  var map = document.createElement('nav');
  map.className = 'map';
  map.setAttribute('aria-label', 'The areas of the update');
  Array.prototype.forEach.call(document.querySelectorAll('.area'), function (area) {
    var h2 = area.querySelector('h2'), items = Array.prototype.slice.call(area.querySelectorAll('.items li'));
    if (!h2 || !items.length) return;
    var name = (h2.firstChild && h2.firstChild.nodeType === 3 ? h2.firstChild.textContent : h2.textContent).trim();
    if (!area.id) area.id = name.toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-|-$/g, '');
    var states = items.map(state), c = {d: 0, n: 0, p: 0};
    states.forEach(function (s) { c[s]++; });

    var head = document.createElement('div'), line = document.createElement('p');
    head.className = 'area-head';
    line.className = 'count';
    line.textContent = counted(c, items.length);
    area.insertBefore(head, h2);
    head.appendChild(h2);
    head.appendChild(holes(states));
    head.appendChild(line);

    var tile = document.createElement('a'), b = document.createElement('b'), s = document.createElement('span');
    tile.className = 'tile';
    tile.href = '#' + area.id;
    b.textContent = name;
    s.textContent = line.textContent;
    tile.appendChild(b);
    tile.appendChild(holes(states));
    tile.appendChild(s);
    map.appendChild(tile);

    items.forEach(function (li) {
      var h3 = li.querySelector('h3'), p = li.querySelector('p');
      if (!h3 || !p) return;
      li.classList.add('fold');
      h3.setAttribute('role', 'button');
      h3.setAttribute('tabindex', '0');
      h3.setAttribute('aria-expanded', 'false');
      function flip() { h3.setAttribute('aria-expanded', li.classList.toggle('open') ? 'true' : 'false'); }
      h3.addEventListener('click', flip);
      h3.addEventListener('keydown', function (e) {
        if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); flip(); }
      });
    });
  });
  host.parentNode.insertBefore(map, host);

  // ---- every text at once, and back
  var all = document.createElement('button'), shut = true;
  all.type = 'button';
  all.className = 'openall';
  all.textContent = 'Open every item';
  all.addEventListener('click', function () {
    shut = !shut;
    every.forEach(function (li) {
      li.classList.toggle('open', !shut);
      var h3 = li.querySelector('h3');
      if (h3) h3.setAttribute('aria-expanded', shut ? 'false' : 'true');
    });
    all.textContent = shut ? 'Open every item' : 'Close every item';
  });
  host.parentNode.insertBefore(all, host);
})();
