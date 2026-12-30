"use strict";

const cards = new Map();
const connection = document.querySelector("#connection");
const channels = document.querySelector("#channels");
const template = document.querySelector("#channel");
const integers = new Intl.NumberFormat();
const followDial = new URLSearchParams(window.location.search).has("follow") && window.parent !== window;
let player;
let dialFrequency;
let readyFrequency;
let statusTimer;
let statusPending = false;

function metric(value, unit) {
    return value === null ? "—" : `${value.toFixed(1)} ${unit}`;
}

function updateCard(channel, rate) {
    let card = cards.get(channel.id);
    if (!card) {
        const node = template.content.firstElementChild.cloneNode(true);
        const put = (selector, value) => { node.querySelector(selector).textContent = value; };
        card = { node, put, button: node.querySelector("button"), rate };
        cards.set(channel.id, card);
        channels.append(node);
        card.button.setAttribute("aria-label", `Listen to ${channel.name}`);
        card.button.addEventListener("click", () => toggleAudio(channel.id, card));
    }
    const { node, put } = card;
    put(".name", channel.name);
    const frequency = channel.frequency_hz ? `${(channel.frequency_hz / 1e6).toFixed(6)} MHz USB · ` : "";
    put(".source", `${frequency}${channel.group} · SSRC ${channel.ssrc}`);
    const state = node.querySelector(".state");
    state.textContent = !channel.active ? (channel.tune_failed ? "Tuner unavailable" : "No RTP") : channel.sync ? "In sync" :
        channel.mistune ? (channel.mistune > 0 ? "Audio pitch high" : "Audio pitch low") : "Searching";
    state.dataset.state = channel.sync ? "sync" : channel.mistune ? "mistuned" : "";
    put(".snr", metric(channel.snr_db, "dB"));
    put(".offset", metric(channel.offset_hz, "Hz"));
    put(".clock", metric(channel.clock_ppm, "ppm"));
    node.querySelector("meter").value = channel.level_dbfs ?? -70;
    put(".level", metric(channel.level_dbfs, "dBFS"));
    const input = channel.input_rate ? `${integers.format(channel.input_rate)} Hz · ` : "";
    put(".transport", `${input}${integers.format(channel.packets)} packets · ` +
        `${integers.format(channel.missing)} skipped · ${integers.format(channel.late)} late · ` +
        `${integers.format(channel.invalid)} invalid · ${integers.format(channel.resets)} resets`);
}

function scheduleStatus(delay) {
    clearTimeout(statusTimer);
    statusTimer = setTimeout(pollStatus, delay);
}

async function pollStatus() {
    if (statusPending || (followDial && !dialFrequency)) return;
    statusPending = true;
    const frequency = dialFrequency;
    try {
        const options = { signal: AbortSignal.timeout(4000) };
        if (followDial) {
            options.method = "POST";
            options.headers = {"Content-Type": "application/json"};
            options.body = JSON.stringify(frequency);
        }
        const response = await fetch(followDial ? "api/dial" : "api/channels", options);
        if (frequency !== dialFrequency) return;
        if (followDial && response.status === 503) {
            connection.textContent = "The FreeDV tuners are busy. Retrying…";
            return;
        }
        if (!response.ok) throw Error();
        const data = await response.json();
        if (frequency !== dialFrequency) return;
        const startAudio = followDial && readyFrequency !== frequency;
        if (followDial) readyFrequency = frequency;
        data.channels.forEach(channel => updateCard(channel, data.audio_rate));
        if (startAudio && player) pollAudio(player);
        const connected = data.channels.filter(channel => channel.active).length;
        connection.textContent = `${connected} of ${data.channels.length} channels receiving RTP`;
    } catch {
        if (frequency !== dialFrequency) return;
        connection.textContent = "Receiver unavailable. Retrying…";
        for (const card of cards.values()) {
            const state = card.node.querySelector(".state");
            state.textContent = "Unavailable";
            state.dataset.state = "";
        }
    } finally {
        statusPending = false;
        scheduleStatus(frequency === dialFrequency ? 750 : 250);
    }
}

function clearAudioStream(current) {
    current.cancel.abort();
    current.cancel = new AbortController();
    for (const source of current.sources) source.stop();
    current.sources.clear();
    current.cursor = undefined;
    current.next = 0;
}

function stopAudio() {
    if (!player) return;
    const current = player;
    player = undefined;
    clearAudioStream(current);
    current.context.close().catch(() => {});
    current.card.button.textContent = "Listen";
    current.card.button.setAttribute("aria-pressed", "false");
    current.card.put(".audio-status", "");
}

async function toggleAudio(id, card) {
    const alreadyListening = player?.id === id;
    stopAudio();
    if (alreadyListening) return;
    let current;
    try {
        const context = new AudioContext();
        current = { id, card, context, cancel: new AbortController(), next: 0, sources: new Set() };
        player = current;
        card.button.textContent = "Stop";
        card.button.setAttribute("aria-pressed", "true");
        card.put(".audio-status", "Waiting for decoded speech…");
        await context.resume();
        if (player === current) pollAudio(current);
    } catch {
        if (player === current) stopAudio();
        card.put(".audio-status", "Audio could not start in this browser.");
    }
}

async function pollAudio(current) {
    if (player !== current || (followDial && !readyFrequency)) return;
    const { id, card, context, cancel } = current;
    const stillCurrent = () => player === current && current.cancel === cancel;
    const retry = () => setTimeout(() => {
        if (stillCurrent()) pollAudio(current);
    }, 80);
    const query = current.cursor === undefined ? "" : `?since=${current.cursor}`;
    const path = followDial ? `api/dial/audio/${readyFrequency}` : `api/audio/${id}`;
    const timer = setTimeout(() => {
        if (stillCurrent()) {
            stopAudio();
            card.put(".audio-status", "Audio timed out. Select Listen to reconnect.");
        }
    }, 4000);
    try {
        const response = await fetch(path + query, { signal: cancel.signal });
        if (followDial && response.status === 404 && stillCurrent()) {
            clearAudioStream(current);
            readyFrequency = undefined;
            scheduleStatus(0);
            return;
        }
        if (!response.ok) throw Error();
        const bytes = await response.arrayBuffer();
        if (!stillCurrent()) return;
        const start = response.headers.get("X-PCM-Start");
        const cursor = response.headers.get("X-PCM-Next");
        if (bytes.byteLength) {
            const count = bytes.byteLength / 2;
            const buffer = context.createBuffer(1, count, card.rate);
            const pcm = new DataView(bytes);
            const samples = buffer.getChannelData(0);
            for (let index = 0; index < count; index++)
                samples[index] = pcm.getInt16(index * 2, true) / 32768;

            const source = context.createBufferSource();
            source.buffer = buffer;
            source.connect(context.destination);
            current.sources.add(source);
            source.onended = () => current.sources.delete(source);
            const now = context.currentTime;
            const onTime = start === current.cursor && current.next >= now;
            const playAt = onTime ? current.next : now + 0.12;
            source.start(playAt);
            current.next = playAt + buffer.duration;
            card.put(".audio-status", "Playing decoded speech");
        } else if (current.next <= context.currentTime) {
            card.put(".audio-status", "Waiting for decoded speech…");
        }
        current.cursor = cursor;
        retry();
    } catch {
        if (!stillCurrent()) return;
        stopAudio();
        card.put(".audio-status", "Audio connection lost. Select Listen to reconnect.");
    } finally {
        clearTimeout(timer);
    }
}

if (followDial) {
    connection.textContent = "Waiting for Main Tuning…";
    window.addEventListener("message", event => {
        if (event.origin !== window.location.origin || event.source !== window.parent ||
            event.data?.type !== "ka9q-freedv-dial") return;
        const frequency = event.data.frequency;
        if (!Number.isSafeInteger(frequency) || frequency === dialFrequency) return;
        readyFrequency = undefined;
        if (player) {
            clearAudioStream(player);
            player.card.put(".audio-status", "Waiting for decoded speech…");
        }
        for (const card of cards.values()) {
            card.put(".source", `${(frequency / 1e6).toFixed(6)} MHz USB`);
            card.put(".state", "Tuning");
            card.node.querySelector(".state").dataset.state = "";
            for (const selector of [".snr", ".offset", ".clock", ".level", ".transport"])
                card.put(selector, "—");
            card.node.querySelector("meter").value = -70;
        }
        if (frequency < 100000 || frequency > 30000000) {
            dialFrequency = undefined;
            connection.textContent = "Tune between 100 kHz and 30 MHz for FreeDV.";
        } else {
            dialFrequency = frequency;
            connection.textContent = "Tuning FreeDV…";
            scheduleStatus(250);
        }
    });
} else {
    pollStatus();
}
