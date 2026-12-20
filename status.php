<script type='text/javascript'>
var bzApi = 'api/plugin-apis/';
var bzDragging = {};      // zone name -> true while its slider is held
var bzSendTimers = {};
var bzModelNames = [];
var bzLastModelsInput = null;

function bzUrlName(name) {
    return encodeURIComponent(name);
}

// ---------- live levels ----------

function bzSend(name, val) {
    clearTimeout(bzSendTimers[name]);
    bzSendTimers[name] = setTimeout(function () {
        $.get(bzApi + 'BrightnessZones/' + bzUrlName(name) + '/' + val);
    }, 60);
}

function bzLevelRow(name, info, isMaster) {
    var row = $('<tr></tr>').attr('data-zone', name);
    var label = $('<td class="text-nowrap fw-bold"></td>').text(name);
    var slider = $('<input type="range" min="0" max="200" class="form-range bzSlider">').val(info.brightness);
    var value = $('<td class="bzValue text-end text-nowrap"></td>');
    var extra = $('<td class="bzExtra text-muted small text-nowrap"></td>');
    slider.on('input', function () {
        bzDragging[name] = true;
        value.text(this.value);
        bzSend(name, this.value);
    }).on('change', function () {
        bzSend(name, this.value);
        setTimeout(function () { delete bzDragging[name]; }, 1500);
    });
    row.append(label).append($('<td class="bzSliderCell"></td>').append(slider)).append(value).append(extra);
    bzFillRow(row, info, isMaster);
    return row;
}

function bzFillRow(row, info, isMaster) {
    var name = row.attr('data-zone');
    if (!bzDragging[name]) {
        row.find('.bzSlider').val(info.brightness);
        row.find('.bzValue').text(info.brightness);
    }
    var bits = [];
    if (info.fading) bits.push('fading to ' + info.target);
    if (!isMaster) bits.push((info.followMaster === false ? 'ignores Master, ' : '') + 'output ' + info.effective + '%');
    bits.push(info.channels + ' ch');
    row.find('.bzExtra').text(bits.join(' \u00b7 '));
    row.toggleClass('table-warning', !isMaster && info.channels == 0 && info.definedChannels > 0);
}

function bzLoadLevels() {
    $.getJSON(bzApi + 'BrightnessZones').done(function (s) {
        var body = $('#bzLevels tbody');
        var names = ['Master'].concat(s.zones.map(function (z) { return z.name; }));
        var current = body.find('tr').map(function () { return $(this).attr('data-zone'); }).get();
        if (current.join('\n') != names.join('\n')) {
            body.empty();
            body.append(bzLevelRow('Master', s.master, true));
            s.zones.forEach(function (z) { body.append(bzLevelRow(z.name, z, false)); });
        } else {
            bzFillRow(body.find('tr').eq(0), s.master, true);
            s.zones.forEach(function (z, i) { bzFillRow(body.find('tr').eq(i + 1), z, false); });
        }
        var note = [];
        if (s.zones.length == 0) note.push('No zones yet: add some below. Until then Master applies to every channel.');
        if (!s.outputsKnown) note.push('Channel counts appear once FPP starts sending output.');
        else note.push(s.excludedChannels + ' channels excluded. A highlighted zone controls no channels: zones lower in the list (or excludes) cover all of it.');
        $('#bzLevelsNote').text(note.join(' '));
    }).fail(function () {
        $('#bzLevelsNote').text('Could not reach the plugin. Is fppd running?');
    });
}

// ---------- zone editor ----------

function bzZoneEditRow(z) {
    var row = $('<tr class="bzZoneRow"></tr>');
    row.append($('<td></td>').append($('<input type="text" class="form-control form-control-sm bzName" maxlength="64" placeholder="Zone name">').val(z.name || '')));
    row.append($('<td></td>').append($('<input type="text" class="form-control form-control-sm bzRanges" placeholder="e.g. 1-512,1000">').val(z.ranges || '')));
    var models = $('<input type="text" class="form-control form-control-sm bzModels" placeholder="e.g. Roof*, Tree">').val(z.models || '');
    models.on('focus', function () { bzLastModelsInput = this; $('#bzModelTarget').text('Adding to: ' + (row.find('.bzName').val() || 'this zone')); });
    row.append($('<td></td>').append(models));
    var follow = $('<input type="checkbox" class="form-check-input bzFollow" title="Follows Master">').prop('checked', z.followMaster !== false);
    row.append($('<td class="text-center"></td>').append(follow));
    var btns = $('<td class="text-nowrap"></td>');
    btns.append($('<button type="button" class="btn btn-sm btn-outline-secondary me-1" title="Move up">&uarr;</button>').on('click', function () { row.prev().before(row); }));
    btns.append($('<button type="button" class="btn btn-sm btn-outline-secondary me-1" title="Move down">&darr;</button>').on('click', function () { row.next().after(row); }));
    btns.append($('<button type="button" class="btn btn-sm btn-outline-danger" title="Remove">&times;</button>').on('click', function () { row.remove(); }));
    row.append(btns);
    return row;
}

function bzAddZone() {
    $('#bzZones tbody').append(bzZoneEditRow({}));
    $('#bzZones tbody tr:last .bzName').focus();
}

function bzLoadConfig() {
    $.getJSON(bzApi + 'BrightnessZonesConfig').done(function (d) {
        var cfg = d.config || {};
        var body = $('#bzZones tbody').empty();
        (cfg.zones || []).forEach(function (z) { body.append(bzZoneEditRow(z)); });
        $('#bzExcludeRanges').val(cfg.excludeRanges || '');
        $('#bzExcludeModels').val(cfg.excludeModels || '');
        bzShowResolution(d.resolution || {});
    });
}

function bzSaveConfig() {
    var cfg = { zones: [], excludeRanges: $('#bzExcludeRanges').val(), excludeModels: $('#bzExcludeModels').val() };
    $('#bzZones tbody tr').each(function () {
        cfg.zones.push({
            name: $(this).find('.bzName').val().trim(),
            ranges: $(this).find('.bzRanges').val(),
            models: $(this).find('.bzModels').val(),
            followMaster: $(this).find('.bzFollow').prop('checked')
        });
    });
    $.ajax({
        url: bzApi + 'BrightnessZonesConfig',
        method: 'POST',
        contentType: 'application/json',
        data: JSON.stringify(cfg),
        dataType: 'json'
    }).done(function (d) {
        $.jGrowl('Zones saved.', { themeState: 'success' });
        bzShowResolution(d.resolution || {});
        bzLoadLevels();
    }).fail(function (x) {
        var msg = 'Failed to save the zones.';
        try { msg = JSON.parse(x.responseText).error || msg; } catch (e) {}
        DialogError('Brightness Zones', msg);
    });
}

function bzShowResolution(info) {
    var div = $('#bzResolution').empty();
    function modelText(list) {
        var parts = [];
        (list || []).forEach(function (e) {
            if (e.models.length == 0) parts.push(e.entry + ': no match');
            else parts.push(e.entry + ': ' + e.models.map(function (m) { return m.name; }).join(', '));
        });
        return parts.join('; ');
    }
    var rows = (info.zones || []).map(function (z) {
        return $('<tr></tr>').append($('<td></td>').text(z.name))
            .append($('<td class="text-end"></td>').text(z.definedChannels))
            .append($('<td class="text-break small"></td>').text(modelText(z.models)));
    });
    if (rows.length) {
        var t = $('<table class="table table-sm"><thead><tr><th>Zone</th><th class="text-end">Channels</th><th>Models matched</th></tr></thead><tbody></tbody></table>');
        rows.forEach(function (r) { t.find('tbody').append(r); });
        div.append($('<div class="table-responsive"></div>').append(t));
    }
    if ((info.excludeModels || []).length) div.append($('<div class="small"></div>').text('Excluded models: ' + modelText(info.excludeModels)));
    (info.warnings || []).forEach(function (w) { div.append($('<div class="text-danger"></div>').text(w)); });
}

// ---------- model browser ----------

function bzLoadModels() {
    $.ajax({ url: 'api/configfile/model-overlays.json', dataType: 'json' }).done(function (d) {
        var seen = {};
        bzModelNames = [];
        ((d && d.models) || []).forEach(function (m) {
            if (!m || typeof m.Name !== 'string' || !(m.Type === undefined || m.Type === 'Channel')) return;
            var n = m.Name.replace(/\//g, '_').trim();
            if (n && !seen[n]) { seen[n] = true; bzModelNames.push(n); }
        });
        bzModelNames.sort(function (a, b) { return a.localeCompare(b, undefined, { sensitivity: 'base' }); });
        bzFilterModels();
    }).fail(function () {
        $('#bzModelList').text('This FPP has no Pixel Overlay Models. Upload Models from xLights FPP Connect to define zones by model.');
    });
}

function bzFilterModels() {
    var f = $('#bzModelFilter').val().toLowerCase().replace(/ /g, '_');
    var list = $('#bzModelList').empty();
    bzModelNames.filter(function (n) { return n.toLowerCase().indexOf(f) != -1; }).forEach(function (n) {
        list.append($('<button type="button" class="btn btn-sm btn-outline-secondary m-1"></button>').text(n).on('click', function () {
            if (!bzLastModelsInput) { $.jGrowl('Click in a zone\'s Models box first.'); return; }
            var cur = $(bzLastModelsInput).val().trim();
            $(bzLastModelsInput).val(cur ? cur + ', ' + n : n).focus();
        }));
    });
}

$(document).ready(function () {
    bzLoadLevels();
    bzLoadConfig();
    bzLoadModels();
    setInterval(bzLoadLevels, 2000);
});
</script>
<style>
.bzModelScroll { max-height: 14rem; }
#bzLevels td { vertical-align: middle; }
#bzLevels .bzSliderCell { width: 45%; min-width: 10rem; }
#bzLevels .bzExtra { width: 100%; }
</style>

<div id="global" class="settings">
<h2>Brightness Zones</h2>

<div class="container-fluid settingsTable settingsGroupTable">
<h3>Levels</h3>
<p>Master scales everything. Each zone's level is applied on top of Master, so a zone at 50 with Master at 80 outputs at 40%. Channels in no zone follow Master alone. A zone with <b>Follows Master</b> unticked ignores Master and uses its own level only.</p>
<div class="table-responsive"><table id="bzLevels" class="table table-sm"><tbody></tbody></table></div>
<div id="bzLevelsNote" class="small text-muted"></div>

<h3 class="mt-4">Zones</h3>
<p>Define each zone by channel ranges (1-based, comma-separated), by model names, or both. Model names allow <code>*</code> and <code>?</code> wildcards and come from this FPP's Pixel Overlay Models.
If a channel is in more than one zone, <b>the zone lower in the list wins</b>, so you can put a broad zone first and override parts of it below.
Untick <b>Follows Master</b> for a zone that should stay at its own level whatever Master is set to.</p>
<div class="table-responsive"><table id="bzZones" class="table table-sm">
<thead><tr><th style="width:20%">Name</th><th style="width:28%">Channel ranges</th><th style="width:32%">Models</th><th class="text-center text-nowrap">Follows Master</th><th></th></tr></thead>
<tbody></tbody></table></div>
<button type="button" class="buttons btn-outline-secondary" onclick="bzAddZone()">Add Zone</button>

<h4 class="mt-3">Excluded (never dimmed)</h4>
<p class="small">For channels that are not light levels, such as moving head pan and tilt.</p>
<div class="row mb-2"><div class="col-md-2">Channel ranges</div><div class="col-md-6"><input type="text" id="bzExcludeRanges" class="form-control form-control-sm" placeholder="e.g. 12001-12016"></div></div>
<div class="row mb-2"><div class="col-md-2">Models</div><div class="col-md-6"><input type="text" id="bzExcludeModels" class="form-control form-control-sm bzModels" placeholder="e.g. MovingHead*" onfocus="bzLastModelsInput=this; $('#bzModelTarget').text('Adding to: Excluded');"></div></div>

<input type="button" class="buttons btn-success mt-2" value="Save Zones" onclick="bzSaveConfig()">

<div class="mt-3"><b>Resolved by FPP:</b><div id="bzResolution"></div></div>

<h4 class="mt-3">Models on this FPP</h4>
<p class="small">Click in a Models box, then click a model to add it. <span id="bzModelTarget" class="text-muted"></span></p>
<div class="row"><div class="col-12 col-md-4"><input type="text" id="bzModelFilter" class="form-control form-control-sm" placeholder="Filter models" oninput="bzFilterModels()"></div></div>
<div id="bzModelList" class="bzModelScroll overflow-auto border rounded p-1 mt-1">Loading models...</div>

<h3 class="mt-4">Control from elsewhere</h3>
<ul>
<li><b>FPP commands</b> (playlists, schedules, presets, buttons): <code>Zone Brightness</code>, <code>Zone Brightness Adjust</code>, <code>Zone Brightness Fade</code>. The zone can be a name, <code>Master</code>, or a wildcard such as <code>Yard*</code>.</li>
<li><b>REST</b>: <code>http://{ip}/api/plugin-apis/BrightnessZones/{zone}/{0-200}</code>, <code>.../{zone}/Fade/{level}/{seconds}</code>, <code>.../{zone}/Adjust/{delta}</code>; <code>.../BrightnessZones</code> returns every level as JSON.</li>
<li><b>MQTT</b>: publish to <code>{FPP topic}/BrightnessZones/{zone}</code> with a level, <code>ON</code>/<code>OFF</code>, or <code>level,seconds</code> to fade. No zone in the topic means Master.</li>
<li><b>MultiSync</b>: level changes on the player are sent to remotes running this plugin, matched by zone name. Define the zones on each remote with the same names (their channels can differ).</li>
</ul>
</div>
</div>
