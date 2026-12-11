#!/usr/bin/env node
"use strict";

// Minimal com.webos.service.iepg responder used while stock Live TV daemons
// (legacy-broadcast-arib / iepg) are stopped for mirakc.
//
// webOS's Flutter Quick Input Picker (com.webos.app.quickinputpicker) calls
// luna://com.webos.service.iepg/getChannelList on launch and blocks UI rendering
// until it receives a reply. Stock iepg hangs indefinitely when
// legacy-broadcast-arib is masked, whereas stopping iepg entirely causes LS2 to
// stall callers waiting for the static service name. Answering with an empty
// channel list keeps the input picker responsive (~3 ms) with zero /dev/dvb fds.

const Service = require("/usr/lib/node_modules/webos-service");
const service = new Service("com.webos.service.iepg");

if (service.activityManager) {
  service.activityManager.idleTimeout = 0;
}
setInterval(() => {}, 3600 * 1000);

const noopCancel = () => {};

service.register("getChannelList", (msg) => {
  msg.respond({
    returnValue: true,
    subscribed: !!(msg.payload && msg.payload.subscribe),
    channelListCount: 0,
    channelList: [],
    dataType: 0
  });
}, noopCancel);

service.register("getChannelList2", (msg) => {
  msg.respond({
    returnValue: true,
    subscribed: !!(msg.payload && msg.payload.subscribe),
    channelListCount: 0,
    channelList: []
  });
}, noopCancel);

service.register("getChannelGroupList", (msg) => {
  msg.respond({
    returnValue: true,
    subscribed: !!(msg.payload && msg.payload.subscribe),
    groupList: []
  });
}, noopCancel);

service.register("getCountryPolicy", (msg) => {
  msg.respond({
    returnValue: true,
    subscribed: !!(msg.payload && msg.payload.subscribe)
  });
}, noopCancel);

service.register("notifyChannelListChanged", (msg) => {
  msg.respond({
    returnValue: true,
    subscribed: !!(msg.payload && msg.payload.subscribe)
  });
}, noopCancel);

service.register("notifyChannelEditedListChanged", (msg) => {
  msg.respond({
    returnValue: true,
    subscribed: !!(msg.payload && msg.payload.subscribe)
  });
}, noopCancel);

service.register("ping", (msg) => {
  msg.respond({ returnValue: true });
});
