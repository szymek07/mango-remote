'use strict';
'require view';
'require form';
'require fs';
'require poll';
'require ui';
'require dom';

/* LuCI page for mango-remote: live status, radio power, emergency unkey, settings
 * (/etc/config/mango-remote) and the last log lines. The page never sends CAT: the
 * control FIFO accepts only "power on", "power off" and "unkey". */

var STATUS = '/tmp/mango-remote.status';
var CTL = '/tmp/mango-remote.ctl';

function readStatus() {
	return L.resolveDefault(fs.read(STATUS), null).then(function(text) {
		try { return text ? JSON.parse(text) : null; } catch (e) { return null; }
	});
}

function yesno(b, yes, no) {
	return E('span', { 'style': 'color:' + (b ? '#2a2' : '#c33') }, b ? yes : no);
}

function age(s) {
	if (s == null || s < 0) return '';
	if (s < 60) return Math.round(s) + ' s ago';
	if (s < 3600) return Math.round(s / 60) + ' min ago';
	return Math.round(s / 3600) + ' h ago';
}

function row(label, value) {
	return E('tr', { 'class': 'tr' }, [
		E('td', { 'class': 'td left', 'width': '33%' }, label),
		E('td', { 'class': 'td left' }, value)
	]);
}

function statusRows(st) {
	if (!st)
		return [ row(_('Service'), yesno(false, '', _('not running (no status file)'))) ];
	var keyed = st.keyed === 'ptt' ? E('strong', { 'style': 'color:#c33' }, _('PTT') + ' ' + st.keyed_s.toFixed(1) + ' s')
		: st.keyed === 'cw' ? E('strong', { 'style': 'color:#c33' }, _('CW message'))
		: st.keyed === 'wspr' ? E('strong', { 'style': 'color:#c33' }, _('WSPR beacon') + ' ' + st.keyed_s.toFixed(0) + ' s')
		: _('receive');
	var c = st.counters || {};
	var w = st.wspr || {};
	var beacon = !w.enabled ? _('off')
		: [ w.state, ' · ', _('next slot in') + ' ' + w.next_slot_s + ' s', ' (' + (w.freq / 1e6).toFixed(4) + ' MHz',
		    w.left > 0 ? ', ' + w.left + ' ' + _('left, next in') + ' ' + w.next_tx_s + ' s' : ', ' + w.share + ' % ' + _('chance'), ')',
		    ' · ', w.count + ' ' + _('sent'), w.last ? [ E('br'), E('em', {}, w.last) ] : '' ];
	return [
		row(_('Service'), [ yesno(true, _('running'), ''), ' · ', _('up') + ' ' + Math.round(st.uptime / 60) + ' min' ]),
		row(_('Transmitting'), st.allow_tx ? _('allowed') : E('strong', {}, _('blocked (receive only)'))),
		row(_('Client'), st.client ? [ st.client_prog, st.client_name, st.client ].filter(function(x) { return x; }).join(' · ') + ' (' + Math.round(st.session_s / 60) + ' min)' : _('none')),
		row(_('Radio'), keyed),
		row(_('Radio serial (CAT)'), yesno(st.serial, _('present'), _('missing'))),
		row(_('Radio power'), st.power === 'on' ? yesno(true, _('on'), '') : st.power === 'off' ? E('span', {}, _('off')) : yesno(false, '', _('unknown (no CAT)'))),
		row(_('Radio audio codec'), st.power === 'off' ? E('span', {}, _('– (radio off)')) : yesno(st.codec, _('present'), _('missing'))),
		row(_('RX audio / band scope'), st.rx_audio_fps.toFixed(0) + ' / ' + st.scope_fps.toFixed(1) + ' frames/s'),
		row(_('SWR (last / peak)'), st.swr_last.toFixed(2) + ' / ' + st.swr_peak.toFixed(2) + ' · ' + _('limit') + ' ' + st.swr_max.toFixed(1)
			+ (st.swr_lockout_s > 0 ? ' · ' + _('locked out for') + ' ' + st.swr_lockout_s + ' s' : '')),
		row(_('WSPR beacon'), beacon),
		row(_('Last refusal'), st.last_refusal ? [ st.last_refusal, ' ', E('em', {}, age(st.last_refusal_age_s)) ] : _('none')),
		row(_('Counters'), 'CAT ' + c.cat_in + '/' + c.cat_out + ', audio ' + c.audio_out + ', TX audio ' + c.tx_audio
			+ ', refused ' + c.blocked + ', SWR trips ' + c.swr_trips + ', scope ' + c.scope_out)
	];
}

function control(cmd, label) {
	return fs.write(CTL, cmd + '\n').then(function() {
		ui.addNotification(null, E('p', label), 'info');
	}).catch(function(e) {
		ui.addNotification(null, E('p', _('Control failed: ') + e.message), 'danger');
	});
}

return view.extend({
	load: function() {
		return readStatus();
	},

	render: function(st) {
		var table = E('table', { 'class': 'table' }, statusRows(st));
		var log = E('pre', { 'style': 'white-space:pre-wrap;font-size:90%;max-height:20em;overflow:auto' }, '…');

		var status = E('div', { 'class': 'cbi-section' }, [
			E('h3', _('Status')),
			table,
			E('div', { 'class': 'right', 'style': 'margin-top:1em' }, [
				E('button', { 'class': 'btn cbi-button', 'click': ui.createHandlerFn(this, function() {
					return control('power on', _('Radio power on sent (PS1;).'));
				}) }, _('Radio on')),
				' ',
				E('button', { 'class': 'btn cbi-button', 'click': ui.createHandlerFn(this, function() {
					if (!confirm(_('Switch the radio off?'))) return;
					return control('power off', _('Radio power off sent (PS0;).'));
				}) }, _('Radio off')),
				' ',
				E('button', { 'class': 'btn cbi-button', 'click': ui.createHandlerFn(this, function() {
					return control('wspr next', _('The WSPR beacon transmits in the next possible slot.'));
				}) }, _('Beacon: next slot')),
				' ',
				E('button', { 'class': 'btn cbi-button', 'click': ui.createHandlerFn(this, function() {
					return control('wspr cancel', _('WSPR beacon transmission stopped.'));
				}) }, _('Beacon: stop')),
				' ',
				E('button', { 'class': 'btn cbi-button cbi-button-negative', 'click': ui.createHandlerFn(this, function() {
					return control('unkey', _('Unkey sent (TX0;).'));
				}) }, _('Unkey now (TX0;)'))
			])
		]);

		var logSection = E('div', { 'class': 'cbi-section' }, [ E('h3', _('Log')), log ]);

		var m = new form.Map('mango-remote', _('Radio remote'),
			_('Open SCU-LAN10 replacement: the radio on this router\'s USB port, served to SCU-LAN10 clients (POTACAT, Yaesu\'s programs and apps) over the SCU-LAN10 protocol. Station, beacon and schedule settings take effect without a restart; scope, audio and buffer settings restart the service (a connected client reconnects by itself).'));
		var s = m.section(form.NamedSection, 'main', 'mango-remote', _('Settings'));
		var o;

		o = s.option(form.Flag, 'allow_tx', _('Allow transmitting'),
			_('Off: receive only, every key command is refused. On: keying still needs the tuner on, the signal inside the band plan, the power within its limit and a good SWR.'));
		o.rmempty = false;

		o = s.option(form.Value, 'swr_max', _('SWR limit'),
			_('Two readings above this while keyed send TX0; and block keying for 10 s. 0 turns the guard off.'));
		o.datatype = 'range(0,10)';
		o.placeholder = '3.0';

		o = s.option(form.ListValue, 'band_plan', _('Band plan'),
			_('Checked before every key: the whole occupied bandwidth must lie inside the plan and the power within the lowest limit it touches.'));
		o.value('de-a', _('Germany, class A (AFuV Anlage 1)'));
		o.value('us-e', _('USA, Amateur Extra (FCC Part 97)'));
		o.value('us-a', _('USA, Advanced (FCC Part 97)'));
		o.value('us-g', _('USA, General (FCC Part 97)'));
		o.value('us-t', _('USA, Technician (FCC Part 97)'));
		o.value('none', _('No check'));

		o = s.option(form.ListValue, 'scope_div', _('Band scope SPI clock'));
		o.value('6', '375 kHz (~8 frames/s)');
		o.value('5', '750 kHz (~15 frames/s)');
		o.value('4', '1.5 MHz (~15 frames/s, occasional loss)');

		o = s.option(form.Value, 'tx_prebuffer_ms', _('TX audio jitter buffer (ms)'),
			_('TX audio queued before playback starts; covers WiFi gaps. TX0; is held back by the same time so the end is not cut.'));
		o.datatype = 'range(50,1000)';
		o.placeholder = '250';

		o = s.option(form.Value, 'capture_gain', _('RX audio gain'), _('Codec capture level 0–35 (35 = +23 dB).'));
		o.datatype = 'range(0,35)';
		o.placeholder = '35';

		o = s.option(form.Value, 'playback_gain', _('TX audio level'), _('Codec playback level 0–37 (37 = 0 dB).'));
		o.datatype = 'range(0,37)';
		o.placeholder = '37';

		o = s.option(form.Value, 'max_tx', _('Longest transmission (s)'), _('A client\'s PTT is released after this. The WSPR beacon has its own limit of 116 s. The radio\'s TX TIME OUT TIMER is the last line (3 min with the beacon, else 1 min).'));
		o.datatype = 'range(10,600)';
		o.placeholder = '90';

		o = s.option(form.Value, 'idle_off', _('Switch off when unused (min)'), _('A radio switched on from here (this page, the phone page, Home Assistant, the schedule or a client) is switched off after this many minutes without a client, a listener, a transmission or a frequency change. One switched on at its front panel stays on. 0 = never.'));
		o.datatype = 'range(0,1440)';
		o.placeholder = '30';

		o = s.option(form.ListValue, 'radio', _('Transceiver'));
		o.value('ft710', 'FT-710'); o.value('ftdx10', 'FTDX10'); o.value('ftdx101', 'FTDX101D / FTDX101MP');
		o.default = 'ft710';

		o = s.option(form.ListValue, 'baud', _('CAT baud rate'), _('The same as the radio\'s CAT-1 RATE (OPERATION SETTING, GENERAL). By transceiver: what Yaesu\'s SCU-LAN10 setup uses (FT-710 115200, FTDX10/FTDX101 38400). With the radio on and no answer, the server tries the other rates and logs the one that answers.'));
		o.value('', _('By transceiver'));
		['4800', '9600', '19200', '38400', '115200'].forEach(function(v) { o.value(v); });
		o.default = '';

		o = s.option(form.Flag, 'audio_twice', _('Receive audio twice'), _('Every 10 ms audio frame goes out twice, as from the SCU-LAN10: twice the bandwidth (about 130 instead of 65 kB/s), but a lost packet costs nothing. For lossy links.'));
		o.default = '0';

		o = s.option(form.Value, 'listen_port', _('Listen port'), _('Receive audio for the phone page\'s Listen button (8 kHz, needs the page login). 0 = off.'));
		o.datatype = 'or("0",port)';
		o.placeholder = '50080';

		var b = m.section(form.NamedSection, 'main', 'mango-remote', _('WSPR beacon'),
			_('One 110.6 s WSPR transmission in some even-minute slots, only while no client is connected and the router clock is NTP-synced. Every transmission passes the same checks as client keying. The radio\'s VFO A frequency, mode and power are put back afterwards. Needs: transmitting allowed, the tuner tuned once on each beacon frequency, the radio\'s TX TIME OUT TIMER above 2 min and DATA MOD SOURCE = USB.'));

		o = b.option(form.Flag, 'wspr_enabled', _('Beacon on'));
		o.rmempty = false;

		o = b.option(form.Value, 'wspr_call', _('Callsign'), _('Plain callsign without prefix or suffix (WSPR type 1).'));
		o.datatype = 'and(rangelength(3,6),uciname)';

		o = b.option(form.Value, 'wspr_locator', _('Locator'), _('Only the first 4 characters are sent.'));
		o.validate = function(id, v) { return !v || /^[A-Ra-r]{2}[0-9]{2}([A-Xa-x]{2})?$/.test(v) ? true : _('e.g. FN42 or FN42hn'); };

		o = b.option(form.Value, 'wspr_power', _('Power (W)'), _('Set on the radio for the transmission; the message carries the matching dBm.'));
		o.datatype = 'range(1,100)';
		o.placeholder = '5';

		o = b.option(form.Value, 'wspr_share', _('Share of slots (%)'), _('20 % is customary.'));
		o.datatype = 'range(0,100)';
		o.placeholder = '20';

		o = b.option(form.Flag, 'wspr_sched_enabled', _('Schedule on'), _('One transmission at each time below (local time), the dial frequencies in turn.'));
		o.rmempty = false;

		o = b.option(form.DynamicList, 'wspr_sched_time', _('Schedule times'), _('HH:MM, even minutes only (WSPR slots).'));
		o.validate = function(id, v) { return !v || /^([01][0-9]|2[0-3]):[0-5][02468]$/.test(v) ? true : _('e.g. 02:06 – even minutes only'); };

		o = b.option(form.DynamicList, 'wspr_sched_freq', _('Schedule dial frequencies (Hz)'), _('Used in turn, one per scheduled time. Empty: the beacon frequencies below.'));
		o.datatype = 'uinteger';

		o = b.option(form.Flag, 'wspr_sched_power', _('Radio on before, off after'), _('Switch the radio on 90 s before a scheduled time when it is off, and off again after the slot – only if the schedule switched it on and no client connected meanwhile.'));
		o.rmempty = false;

		o = b.option(form.DynamicList, 'wspr_freq', _('Dial frequencies (Hz)'), _('USB dial frequency; the signal lies 1420–1580 Hz above. Used in turn. E.g. 14095600 (20 m), 7038600 (40 m), 10138700 (30 m).'));
		o.datatype = 'uinteger';

		var refreshLog = function() {
			return L.resolveDefault(fs.exec('/sbin/logread', [ '-e', 'mango-remote', '-l', '25' ]), null).then(function(res) {
				var text = res && res.stdout ? res.stdout : _('(no log access)');
				log.textContent = text.split('\n').map(function(l) {
					return l.replace(/^.*?mango-remote\[\d+\]: /, '');
				}).join('\n');
			});
		};

		poll.add(function() {
			return readStatus().then(function(st) {
				dom.content(table, statusRows(st));
			});
		}, 2);
		poll.add(refreshLog, 5);
		refreshLog();

		return m.render().then(function(mapEl) {
			return E([], [ status, mapEl, logSection ]);
		});
	}
});
