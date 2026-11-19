'use strict';
'require view';

/* LuCI entry for mango-remote: everything (status, radio power, unkey, the beacon,
 * every setting and the log) lives on the radio page, /mango-remote/, which logs
 * in through the same rpcd session and ACL. This view only points there, so
 * someone used to OpenWrt finds it under Services. */

return view.extend({
	render: function() {
		var url = '/mango-remote/';
		return E('div', { 'class': 'cbi-map' }, [
			E('h2', _('Radio remote')),
			E('div', { 'class': 'cbi-map-descr' },
				_('Open SCU-LAN10 replacement: the radio on this router\'s USB port, served to SCU-LAN10 clients (POTACAT, Yaesu\'s programs and apps). Status, radio power, the WSPR beacon, all settings and the log are on the radio page.')),
			E('p', {}, E('a', { 'class': 'btn cbi-button cbi-button-action', 'href': url, 'target': '_blank', 'rel': 'noopener' }, _('Open the radio page')))
		]);
	},
	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
