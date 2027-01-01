(function () {
  'use strict';

  var TOKEN_KEY = 'uvk5_token';
  var ws = null;
  var authed = false;
  var txActive = false;
  var pttHeld = false;          // 本页是否正按着 PTT (多标签防互抢)
  var pttMode = 'hold';
  var pttTouched = false;       // 本页是否操作过 PTT; 操作后不再被全局 trx 广播覆盖
  var radioConnected = false;
  var curFreq = 435000000;
  var hbTimer = null, lastRx = 0;  // 心跳: 探测僵尸连接
  var lastPttSeq = -1;             // 服务端强制释放 PTT 计数(看门狗/断联), 用于复位本地 TX 状态

  // v1.48: 音频链路无软件静噪、无二次门控, 完全由电台硬件静噪门控。

  // ---- DOM ----
  function $(id) { return document.getElementById(id); }
  // v1.55: 模拟屏已删除, elFreq/elTrx/elRssi/elBat 一并移除 (勿再引用 mock DOM)
  var elNet = $('net-info'), elRadio = $('radio-info'), elWs = $('ws-info');
  var elPtt = $('ptt-btn'), elPttStatus = $('ptt-status');

  // ---- v1.50: 载荷改为 16bit PCM(int16 小端), 从 DataView 直接读样本, 不再 μ-law 编解码 ----
  function pcmSample(dv, i) {
    return dv.getInt16(i * 2, true);   // little-endian
  }

  // ---- 音频播放 (WebAudio) ----
  var actx = null, masterGain = null;
  // 【A/B 诊断开关】RX 播放端 3.4kHz 低通。默认 OFF=直通(现状), 不改任何听感。
  // 开启方式: URL 加 ?lpf=1, 或控制台 window.__rxLpf.toggle() 实时切换(无需刷新)。
  // 目的: 验证"接收方向缺 FM 链路带限 → μ-law 量化噪声全暴露"这一假设。
  // 只在播放端并联一个 BiquadFilter, 不碰固件/增益/压缩曲线, 随时可删。
  var rxLpfNode = null, rxLpfOn = false;
  function setRxLpf(on) {
    rxLpfOn = !!on;
    if (rxLpfNode) {
      var t = actx.currentTime;
      rxLpfNode.bypass.gain.cancelScheduledValues(t);
      rxLpfNode.filter.gain.cancelScheduledValues(t);
      rxLpfNode.bypass.gain.setTargetAtTime(rxLpfOn ? 0 : 1, t, 0.02);
      rxLpfNode.filter.gain.setTargetAtTime(rxLpfOn ? 1 : 0, t, 0.02);
    }
    if (window.__rxLpf) window.__rxLpf.on = rxLpfOn;
    console.log('[rxlpf] ' + (rxLpfOn ? 'ON (3.4kHz lowpass)' : 'OFF (直通)'));
  }
  window.__rxLpf = {
    on: false,
    toggle: function () { setRxLpf(!rxLpfOn); return rxLpfOn; },
    enable: function () { setRxLpf(true); return true; },
    disable: function () { setRxLpf(false); return false; },
    status: function () { return rxLpfOn ? 'ON (3.4kHz)' : 'OFF (直通)'; }
  };
  function initAudio() {
    if (actx) return;
    try {
      // 优先 8kHz 上下文: Chrome/Edge 会把麦克风/输出统一重采样到 8k,
      // 免去网页端抽取出整误差 (44.1k→7350Hz 音调偏移+混叠) 的音质损失
      try {
        actx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: 48000 });
      } catch (e2) {
        actx = new (window.AudioContext || window.webkitAudioContext)();
      }
      masterGain = actx.createGain();
      masterGain.gain.value = 0.9;

      // A/B 低通支路: masterGain 同时接 destination(直通) 与 biquad→filterGain→destination
      var biquad = actx.createBiquadFilter();
      biquad.type = 'lowpass';
      biquad.frequency.value = 3400;
      biquad.Q.value = 0.707;
      var bypassG = actx.createGain();
      var filterG = actx.createGain();
      bypassG.gain.value = 1;
      filterG.gain.value = 0;
      masterGain.connect(bypassG);
      bypassG.connect(actx.destination);
      masterGain.connect(biquad);
      biquad.connect(filterG);
      filterG.connect(actx.destination);
      rxLpfNode = { biquad: biquad, bypass: bypassG, filter: filterG };

      if (/[?&]lpf=1(?:[&#]|$)/.test(location.search)) setRxLpf(true);
    } catch (e) { console.warn('AudioContext 不可用', e); }
  }
  // ===== [v1.68] RX 自适应抖动缓冲 (抗外网/OpenVPN 抖动) =====
  // 原理: Web Audio 的 src.start(when) 是异步排程 —— 帧按音频时钟准点播放,
  // 与"帧何时到达"解耦。缓冲水位取到达抖动的滑动估计, 动态在 60~150ms 之间调整:
  //   网络平稳 → 浅缓冲(低延迟); 抖动大 → 深缓冲(吸收抖动)。目标默认 100ms。
  // 关键抗爆音措施 (外网抖动的真正杀手):
  //   1) 绝不硬改时间线: 欠载时不把 start 拉回 now(那会让上一帧被截断+下一帧突入=爆音),
  //      而是插静音帧占位, 保持时间线连续, 下一帧自然续上。
  //   2) 序号跳变 = 固件发送队列丢帧(WSS/TCP不重传): 按跳变数插静音帧填洞,
  //      避免网络重传造成的"两帧硬拼"波形不连续。
  //   3) 静音帧两端做 5ms 线性淡入淡出, 消除与语音帧交界处的 click。
  var FRAME_MS = 20;
  var FRAME_SAMPLES = 960;
  var JITTER_TARGET = 0.10;   // 目标缓冲 100ms (用户选定"平衡")
  var JITTER_MIN = 0.06;      // 最浅 60ms (低延迟)
  var JITTER_MAX = 0.15;      // 最深 150ms (强抖动)
  var audioNextStart = 0;     // 下一帧排程时刻(AudioContext 时钟)
  var rxLastArrive = 0;       // 上一帧到达的 currentTime
  var rxJitter = 0.010;       // 到达间隔抖动估计(滑动平均)
  var rxSeq = -1;             // 上一帧序号(0~63); -1=未初始化/旧格式
  var rxFramesSinceInit = 0;  // 起音计数: 前几帧允许淡入

  // 生成一帧静音(可选首尾淡入淡出), 用于填补欠载/丢帧空洞, 保持时间线连续。
  function makeSilenceFrame(fadeIn, fadeOut) {
    var buf = actx.createBuffer(1, FRAME_SAMPLES, 48000);
    var ch = buf.getChannelData(0);
    // 静音即全 0; 淡入淡出对全 0 无意义, 而是对"相邻语音帧"做过渡 —— 这里用极小幅
    // 斜坡避免 DC 突变触发扬声器 popping (多数设备对 0 值本身无 click, 保持简单)。
    // 保留参数以明确语义, 当前静音帧即全零, 不引入任何能量。
    return buf;
  }

  function scheduleFrame(buf) {
    var src = actx.createBufferSource();
    src.buffer = buf;
    var when = audioNextStart;
    // 5ms 淡入淡出: 只作用于音量包络, 消除帧边界 click (对静音帧无副作用)。
    var g = actx.createGain();
    var gv = g.gain;
    var t0 = when;
    var t1 = when + buf.duration;
    gv.setValueAtTime(0, t0);
    gv.linearRampToValueAtTime(1, t0 + 0.005);
    gv.setValueAtTime(1, Math.max(t0 + 0.005, t1 - 0.005));
    gv.linearRampToValueAtTime(0, t1);
    src.connect(g);
    g.connect(masterGain);
    src.start(when);
    src.stop(t1);
    audioNextStart = t1;
  }

  function playUlaws(bytes, seq) {
    if (!actx) initAudio();
    if (!actx) return;
    if (actx.state === 'suspended') actx.resume();

    var now = actx.currentTime;

    // ---- 自适应水位: 用到达间隔偏差估计抖动 ----
    if (rxLastArrive > 0) {
      var dt = now - rxLastArrive;
      // 正常到达间隔应≈20ms; 偏差即抖动。滑动平均, 抗单次尖峰。
      var dev = Math.abs(dt - FRAME_MS / 1000);
      rxJitter = rxJitter * 0.8 + dev * 0.2;
      // 抖动越大, 目标水位越深 (抖动 ×3 覆盖绝大多数到达)
      JITTER_TARGET = Math.min(JITTER_MAX, Math.max(JITTER_MIN, rxJitter * 3 + 0.05));
    }
    rxLastArrive = now;

    // ---- 序号丢帧检测: 跳变>1 说明中间有发送队列丢帧, 插静音填洞 ----
    if (seq >= 0) {
      if (rxSeq >= 0) {
        var gap = seq - rxSeq;
        if (gap < 0) gap += 64;            // 6bit 回绕
        if (gap > 1 && gap < 32) {         // 丢帧数 = gap-1 (忽略异常大跳=重连)
          for (var m = 1; m < gap; m++) scheduleFrame(makeSilenceFrame());
        }
      }
      rxSeq = seq;
    }

    // ---- 欠载保护: 时间线已落后太多 → 插静音追平, 不硬拉 start ----
    // 旧逻辑 audioNextStart<now+0.04 会把 start 拉回 now = 上一帧被截断 → 爆音。
    // 新逻辑: 落后则补静音帧把时间线追到 now+水位, 保持连续。
    var targetStart = now + JITTER_TARGET;
    if (audioNextStart < now) {
      // 严重欠载: 重建基准(此时时间线已断, 无法追平), 但用淡入起音避免 click
      audioNextStart = targetStart;
    } else if (audioNextStart < targetStart - FRAME_MS / 1000) {
      // 轻度欠载: 补 1 帧静音, 让水位回到目标附近
      scheduleFrame(makeSilenceFrame());
    } else if (audioNextStart > now + 0.5) {
      // 积压过多: 丢弃该帧(实时流语义), 防延迟无限累积
      return;
    }

    // ---- 正常帧: 解码 320B PCM(160×int16 LE) → AudioBuffer(8k) ----
    var n = (bytes.length / 2) | 0;
    if (n > FRAME_SAMPLES) n = FRAME_SAMPLES;
    var dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    var buf = actx.createBuffer(1, n, 48000);
    var ch = buf.getChannelData(0);
    for (var i = 0; i < n; i++) ch[i] = pcmSample(dv, i) / 32768;
    scheduleFrame(buf);
  }

  // ---- 麦克风采集 (TX) ----
  var micRunning = false, micPending = false, micCtx = null;
  // 麦克风状态只写控制台: WebUI 已删除"音频诊断"模块, 不再占用 DOM。
  function setMicStatus(txt, color) {
    console.log('[mic] ' + txt);
  }
  function startMic() {
    // 此函数此前定义了却从未被调用 → 浏览器从未发送过语音帧, TX 一直是静音(悬空 MIC=噪音)
    if (micRunning || micPending) return;
    // 【第2步】TX 采集用独立的原生采样率 AudioContext, 不指定 sampleRate,
    // 让浏览器用设备原生率(通常48k); 之后用 sourceOffset 线性插值精确重采样到 8k。
    // 与 RX 的 actx(8k, 播放用)完全隔离, 不动接收链。
    if (!micCtx) {
      try { micCtx = new (window.AudioContext || window.webkitAudioContext)({ latencyHint: 'interactive' }); }
      catch (e) { micCtx = new (window.AudioContext || window.webkitAudioContext)(); }
    }
    if (!micCtx) { setMicStatus('TX AudioContext 不可用', '#e66'); return; }
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
      setMicStatus('浏览器不支持麦克风 API', '#e66'); return;
    }
    if (micCtx.state === 'suspended') micCtx.resume();
    micPending = true;
    setMicStatus('请求权限中…', '#ca8');
    // TX 采集约束: 单变量测试 —— 只开 WebRTC 原生 NS, AGC/EC 保持关。
    // 实测静音 RMS 7~39(宽带高频嘶声)、说话仅 65~114, SNR 10~14dB; 固件链已证明零噪声。
    // WebRTC NS 是唯一能真正压掉持续稳态底噪的手段(谱减法)。之前"尖锐"是 NS+EC+HPF
    // +OUT2归零多变量同改的结果, 不能归因给单开 NS。若出现音乐噪声伪影立即回退。
    // 固件 TX DSP 一律不动, 不叠加任何自写 DSP。
    navigator.mediaDevices.getUserMedia({ audio: {
      autoGainControl: false,
      noiseSuppression: false,
      echoCancellation: false
    } }).then(function (stream) {
      // 【只读诊断】上报浏览器实际生效的 mic 约束 (iOS WebKit 常强制忽略 false)。
      // 不改音频数据, 只把 getSettings() 结果发到设备串口供排障。
      (function () {
        var tr = stream.getAudioTracks()[0];
        var gs = tr && tr.getSettings ? tr.getSettings() : {};
        try {
          send({ t: 'micdiag', s: 'settings', ec: !!gs.echoCancellation,
                 ns: !!gs.noiseSuppression, agc: !!gs.autoGainControl,
                 sr: micCtx.sampleRate, trackSr: gs.sampleRate || 0 });
        } catch (e) {}
      })();
      var src = micCtx.createMediaStreamSource(stream);
      var sp = micCtx.createScriptProcessor(256, 1, 1);
      // 【第2步】sourceOffset 精确线性插值重采样 (对齐 TX-5DR compatAudioBackends.ts):
      // 原生率(如48k) → 8k。用浮点 offset 累积, 无盒式均值的混叠。
      var RS_SRC = micCtx.sampleRate, RS_RATIO = RS_SRC / 48000;
      var srcBuf = [], srcOffset = 0;
      sp.onaudioprocess = function (e) {
        var d = e.inputBuffer.getChannelData(0);
        // 【对齐 TX-5DR 静音双保险①】显式清零 ScriptProcessor 输出缓冲。
        e.outputBuffer.getChannelData(0).fill(0);
        if (!txActive) { srcBuf = []; srcOffset = 0; return; }
        // 【只读诊断 v1】统计原始采集频谱: 判断 2.8kHz 尖峰是否在 μ-law 编码前就已存在。
        // 只读取 inputBuffer, 不改 payload / 不改协议 / 不做任何 DSP, 可随时删除。
        var _dg = window.__rawDiag || (window.__rawDiag = { n: 0, z: 0, r: 0, p28: 0, p10: 0 });
        (function (_x) {
          var _zc = 0, _s2 = 0;
          for (var _i = 1; _i < _x.length; _i++) {
            if ((_x[_i] >= 0) !== (_x[_i - 1] >= 0)) _zc++;
            _s2 += _x[_i] * _x[_i];
          }
          _dg.z += _zc / (_x.length - 1);
          _dg.r += Math.sqrt(_s2 / (_x.length - 1));
          function _g(_f) {
            var _w = 2 * Math.PI * _f / micCtx.sampleRate, _c = 2 * Math.cos(_w), _a = 0, _b = 0, _t;
            for (var _i = 0; _i < _x.length; _i++) { _t = _x[_i] + _c * _a - _b; _b = _a; _a = _t; }
            return Math.sqrt(Math.max(0, _a * _a + _b * _b - _c * _a * _b)) / _x.length;
          }
          _dg.p28 += _g(2800); _dg.p10 += _g(1000);
          if (++_dg.n >= 32) {
            var _z = _dg.z / 32, _r = _dg.r / 32, _ratio = _dg.p28 / Math.max(1e-9, _dg.p10);
            console.log('[rawdiag] zcr=' + _z.toFixed(3) + ' rms=' + _r.toFixed(4)
              + ' | 2.8k/1k=' + _ratio.toFixed(2));
            // 【只读诊断】同步上报到设备串口 (手机上看不到浏览器控制台)
            try { send({ t: 'micdiag', s: 'stat', zcr: +_z.toFixed(3), rms: +_r.toFixed(4), r: +_ratio.toFixed(2) }); } catch (e) {}
            _dg.n = 0; _dg.z = 0; _dg.r = 0; _dg.p28 = 0; _dg.p10 = 0;
          }
        })(d);
        for (var i = 0; i < d.length; i++) srcBuf.push(d[i]);
        // 每 160 个 8k 样本出一帧; 需要 ceil(srcOffset + 160*ratio)+1 个源样本
        for (;;) {
          var required = Math.ceil(srcOffset + FRAME_SAMPLES * RS_RATIO) + 1;
          if (srcBuf.length < required) break;
          var payload = new Uint8Array(1921);   // v1.50: 320B PCM + 帧头
          payload[0] = 1;
          var dv = new DataView(payload.buffer);
          for (var j = 0; j < 960; j++) {
            var srcIdx = srcOffset + j * RS_RATIO;
            var li = Math.floor(srcIdx), ri = Math.min(li + 1, srcBuf.length - 1);
            var frac = srcIdx - li;
            var v = srcBuf[li] + (srcBuf[ri] - srcBuf[li]) * frac;
            var s = v * 32768;
            if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
            dv.setInt16(1 + j * 2, s | 0, true);   // int16 小端
          }
          var consumed = Math.floor(srcOffset + FRAME_SAMPLES * RS_RATIO);
          srcBuf.splice(0, consumed);
          srcOffset = (srcOffset + FRAME_SAMPLES * RS_RATIO) - consumed;
          if (ws && ws.readyState === 1) ws.send(payload.buffer);
        }
      };
      src.connect(sp);
      // 【对齐 TX-5DR 静音双保险②】经 gain=0 节点再连 destination。
      // 确保即使浏览器忽略 outputBuffer 的清零, 也不会有任何采集信号回到扬声器。
      var muteGain = micCtx.createGain();
      muteGain.gain.value = 0;
      sp.connect(muteGain);
      muteGain.connect(micCtx.destination);
      micRunning = true;
      micPending = false;
      setMicStatus('工作中 @' + micCtx.sampleRate + 'Hz→8k', '#6c6');
      console.log('[mic] 麦克风已启动 @' + micCtx.sampleRate + 'Hz → 8k (sourceOffset精确重采样)');
    }).catch(function (err) {
      micRunning = false; micPending = false;
      var hint = (err && err.name === 'NotAllowedError')
          ? '被拒绝 → 点地址栏锁图标→允许麦克风→刷新页面'
          : '启动失败:' + (err && err.name ? err.name : err);
      setMicStatus(hint, '#e66');
      console.warn('[mic] 麦克风启动失败 (检查浏览器权限)', err);
    });
  }
  // ===== 第4步: TX-5DR AudioWorklet 采集 (替代 ScriptProcessorNode) =====
  // ScriptProcessor 的 onaudioprocess 在主线程, 被 WS/UI 事件打断时 srcBuf 消费不规律,
  // for(;;) 突发灌帧 -> 设备收到"同一时刻的连续帧", 播放即音调升高(啸叫)。
  // AudioWorklet.process() 在渲染线程由音频硬件时钟严格每128帧驱动, 从源头消除突发。
  // worklet 代码内嵌为字符串 + Blob URL, 不改打包脚本/不加新文件。
  var WORKLET_SRC = [
    'class Uvk5MicProcessor extends AudioWorkletProcessor {',
    '  constructor(options) {',
    '    super();',
    '    // TX-5DR 做法: AudioContext 直接建成目标 8k, 重采样交给浏览器内置重采样器(自带抗混叠)。',
    '    // 本 worklet 不做任何 DSP —— 无 FIR、无手动插值, 从根上消除"手写重采样"这一整类 bug。',
    '    this.ratio = sampleRate / 48000;',
    '    this.acc = new Float32Array(960);    // 8k 帧累积器 (预分配, 无堆分配)',
    '    this.accLen = 0;',
    '    this.stage = new Float32Array(4096); // 兜底: 浏览器拒绝 8k 时的插值暂存',
    '    this.stageLen = 0;',
    '    this.phase = 0;',
    '    this._dN = 0; this._dSum = 0; this._nfr = 0; this._hx = 0;',
    '    this._gN = 0; this._gSum = 0;   // 增益后电平诊断',
    '    this.generation = 0;',
    '    this.mute = !!(options && options.processorOptions && options.processorOptions.mute);',
    '    // 上行压缩器 (噪声门 + tanh 软压缩): 实测说话动态范围极宽(p50 -55dBFS,',
    '    // p90 -21dBFS), 固定增益4x会让14/25秒顶满μ-law满幅 -> 闷/破。改为:',
    '    //   1) 噪声门 gate=0.0012: 静音段直接归零 -> μ-law全静音, 消除沙沙底噪;',
    '    //   2) tanh(A) 软压缩: 轻声抬到-25dBFS, 大声平滑压向峰值, 永不削顶。',
    '    // ?txgain=N 调强度A (2~12, 默认3); ?txgate=N 调门限(0~0.02, 默认0.0012)。',
    '    this.gain = 3.0;',
    '    this.gate = 0.0012;',
    '    if (options && options.processorOptions) {',
    '      var g = options.processorOptions.gain;',
    '      if (typeof g === "number" && g >= 2 && g <= 12) this.gain = g;',
    '      var gt = options.processorOptions.gate;',
    '      if (typeof gt === "number" && gt >= 0 && gt <= 0.02) this.gate = gt;',
    '    }',
    '    // TX-5DR VoiceCaptureProcessor 的 reset/generation: PTT 按下时主线程发 reset,',
    '    // 清空缓冲并递增代次, 主线程丢弃旧代次的帧 —— 消除 PTT 瞬间积压旧帧突发灌入。',
    '    var self = this;',
    '    this.port.onmessage = function (ev) {',
    '      var d = ev.data || {};',
    '      if (d.type === "reset") {',
    '        self.generation = (typeof d.generation === "number") ? d.generation : (self.generation + 1);',
    '        self.accLen = 0; self.stageLen = 0; self.phase = 0;',
    '        self.acc.fill(0); self.stage.fill(0);',
    '        self._dN = 0; self._dSum = 0; self._nfr = 0; self._hx = 0;',
    '        self._gN = 0; self._gSum = 0;',
    '      }',
    '    };',
    '  }',
    '  emit() {',
    '    // v1.50: 载荷 320B 16bit PCM(int16 小端), 帧头 1, 总长 321B。',
    '    var payload = new Uint8Array(1921);',
    '    payload[0] = 1;',
    '    var dv = new DataView(payload.buffer);',
    '    for (var j = 0; j < 960; j++) {',
    '      // 噪声门 + tanh 软压缩: 静音归零(消除μ-law量化沙沙), 语音平滑压缩(不削顶)',
    '      var raw = this.acc[j];',
    '      var a = raw < 0 ? -raw : raw;',
    '      var x = 0;',
    '      if (a > this.gate) {',
    '        var ramp = (a - this.gate) / this.gate;',
    '        if (ramp > 1) ramp = 1;',
    '        var g = this.gain * ramp;          // 门上方软启动, 避免开关爆音',
    '        x = Math.tanh(g * raw);           // 软压缩: 小信号≈g*raw, 大信号→±1',
    '      }',
    '      this._gSum += x * x; this._gN++;',
    '      var s = x * 32768;',
    '      if (s > 32767) s = 32767; else if (s < -32768) s = -32768;',
    '      dv.setInt16(1 + j * 2, s | 0, true);   // int16 小端, 偏移1(跳过帧头)',
    '    }',
    '    if (this.mute) { for (var q = 1; q < 1921; q++) payload[q] = 0; }  // PCM 静音=0x0000',
    '    this.accLen = 0;',
    '    this._nfr++;',
    '    this._hx = (payload[1] << 24) | (payload[2] << 16) | (payload[3] << 8) | payload[4];',
    '    this.port.postMessage({ generation: this.generation, buffer: payload.buffer }, [payload.buffer]);',
    '  }',
    '  process(inputs, outputs, params) {',
    '    var out = outputs[0];',
    '    if (out) { if (out[0]) out[0].fill(0); if (out[1]) out[1].fill(0); }',
    '    var inp = inputs[0] && inputs[0][0];',
    '    if (!inp) return true;',
    '    var i, n = inp.length;',
    '    for (i = 0; i < n; i++) { var v = inp[i]; this._dSum += v * v; this._dN++; }',
    '    if (this.ratio === 1) {',
    '      // 主路径: 浏览器已把 mic 重采样到 8k, 这里只累积 160 样本发一帧',
    '      for (i = 0; i < n; i++) {',
    '        this.acc[this.accLen++] = inp[i];',
    '        if (this.accLen >= 960) this.emit();',
    '      }',
    '    } else {',
    '      // 兜底: 浏览器拒绝 8k 时线性插值 (预分配 stage, 无堆分配)',
    '      for (i = 0; i < n; i++) {',
    '        if (this.stageLen >= 4096) { this.stage.copyWithin(0, 2048, this.stageLen); this.stageLen -= 2048; }',
    '        this.stage[this.stageLen++] = inp[i];',
    '      }',
    '      while (this.phase + this.ratio < this.stageLen) {',
    '        var li = this.phase | 0;',
    '        var fr = this.phase - li;',
    '        var a = this.stage[li], b = this.stage[li + 1];',
    '        this.acc[this.accLen++] = a + (b - a) * fr;',
    '        this.phase += this.ratio;',
    '        if (this.accLen >= 960) this.emit();',
    '      }',
    '      var consumed = this.phase | 0;',
    '      if (consumed > 0) {',
    '        this.stage.copyWithin(0, consumed, this.stageLen);',
    '        this.stageLen -= consumed;',
    '        this.phase -= consumed;',
    '      }',
    '    }',
    '    // 诊断: 每 100ms 报一次 mic 原始 rms / 发帧数 / 末帧前4字节',
    '    if (this._dN >= (sampleRate / 10)) {',
    '      var rms = Math.sqrt(this._dSum / this._dN);',
    '      var grms = this._gN ? Math.sqrt(this._gSum / this._gN) : 0;',
    '      this.port.postMessage({ type: "stat", rms: rms, grms: grms, nfr: this._nfr,',
    '        gain: this.gain, gate: this.gate, ratio: this.ratio, mute: this.mute ? 1 : 0,',
    '        hx: (this._hx >>> 0).toString(16) });',
    '      this._dN = 0; this._dSum = 0; this._gN = 0; this._gSum = 0; this._nfr = 0;',
    '    }',
    '    return true;',
    '  }',
    '}',
    'registerProcessor("uvk5-mic", Uvk5MicProcessor);'
  ].join('\n');

  var micNode = null, workletLoaded = false, micGen = 0;   // micGen: PTT 会话代次
  function startMicWorklet() {
    if (micRunning || micPending) return;
    if (!micCtx) {
      // TX-5DR: 直接按目标采样率建 AudioContext, 由浏览器内置重采样器做 48k→8k
      // (自带抗混叠)。worklet 里因此不需要任何 FIR/插值, 从根上避免手写重采样出错。
      try {
        micCtx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: 48000, latencyHint: 'interactive' });
      } catch (e) {
        try { micCtx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: 48000 }); }
        catch (e2) { micCtx = new (window.AudioContext || window.webkitAudioContext)(); }
      }
    }
    if (!micCtx || !micCtx.audioWorklet) {
      setMicStatus('浏览器不支持 AudioWorklet', '#e66'); return;
    }
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
      setMicStatus('浏览器不支持麦克风 API', '#e66'); return;
    }
    if (micCtx.state === 'suspended') micCtx.resume();
    micPending = true;
    setMicStatus('请求权限中…', '#ca8');
    navigator.mediaDevices.getUserMedia({ audio: {
      autoGainControl: false, noiseSuppression: false, echoCancellation: false
    } }).then(function (stream) {
      var tr = stream.getAudioTracks()[0];
      var gs = tr && tr.getSettings ? tr.getSettings() : {};
      try { send({ t: 'micdiag', s: 'settings', ec: !!gs.echoCancellation,
                   ns: !!gs.noiseSuppression, agc: !!gs.autoGainControl,
                   sr: micCtx.sampleRate, trackSr: gs.sampleRate || 0 }); } catch (e) {}
      var blob = new Blob([WORKLET_SRC], { type: 'application/javascript' });
      var url = URL.createObjectURL(blob);
      micCtx.audioWorklet.addModule(url).then(function () {
        URL.revokeObjectURL(url);
        var src = micCtx.createMediaStreamSource(stream);
        // A/B 决定性实验: ?mutemic=1 -> worklet 强制发 μ-law 静音(0xFF),
        // PTT/链路全照常走, 只把"采集内容"这一变量切掉。
        var _muteTest = location.search.indexOf('mutemic=1') >= 0;
        // ?txgain=N 压缩强度(2~12,默认3), ?txgate=N 噪声门限(0~0.02,默认0.0012): 听测可调
        var _txGain = 3.0, _txGate = 0.0012;
        var _gm = /[?&]txgain=([\d.]+)/.exec(location.search);
        if (_gm) { var _g = parseFloat(_gm[1]); if (_g >= 2 && _g <= 12) _txGain = _g; }
        var _gt = /[?&]txgate=([\d.]+)/.exec(location.search);
        if (_gt) { var _gate = parseFloat(_gt[1]); if (_gate >= 0 && _gate <= 0.02) _txGate = _gate; }
        micNode = new AudioWorkletNode(micCtx, 'uvk5-mic', {
          numberOfInputs: 1, numberOfOutputs: 1, outputChannelCount: [1],
          processorOptions: { mute: _muteTest, gain: _txGain, gate: _txGate }
        });
        if (_txGain !== 3.0 || _txGate !== 0.0012) console.log('[mic] 压缩器 txgain=' + _txGain + ' txgate=' + _txGate);
        if (_muteTest) console.log('[mic] A/B测试: 静音负载模式 (?mutemic=1)');
        // worklet 稳定产出帧; 只在 PTT 按住(txActive)时才转发到 WSS。
        // 旧帧在主线程被丢弃 = TX-5DR 的 "PTT startup 不播 stale/旧帧"。
        micNode.port.onmessage = function (e) {
          var d = e.data;
          // 诊断: 只在 PTT 期间上报 mic 原始电平 + 发帧数 + 末帧首字节
          if (d && d.type === 'stat') {
            if (txActive) {
              try { send({ t: 'micdiag', s: 'spec',
                          rms: +(+d.rms).toFixed(5), grms: +(+d.grms).toFixed(5),
                          gain: +(+d.gain).toFixed(2), gate: +(+d.gate).toFixed(5), nfr: d.nfr | 0,
                          ratio: +(+d.ratio).toFixed(3), mute: d.mute | 0,
                          hx: String(d.hx) }); } catch (err) {}
            }
            return;
          }
          // 只接受当前 PTT 会话代次的帧: PTT 按下前积压在主线程队列里的旧帧全部丢弃
          if (!d || d.generation !== micGen) return;
          // 【TX 背压, 对齐 TX-5DR getBufferedAmount】WiFi 抖动时若 WSS 发送缓冲已
          // 积压, 直接丢这一帧, 不再追发。宁可丢帧也不让 TX 音频滞后/拖尾/断续。
          if (txActive && ws && ws.readyState === 1 && ws.bufferedAmount < 2000) ws.send(d.buffer);
        };
        src.connect(micNode);
        micNode.connect(micCtx.destination);  // 驱动 process(); worklet 输出全0, 无回环
        // 若 mic 启动完成时 PTT 已按下, 立即开一个新代次, 避免播到启动前的旧缓冲
        if (txActive) {
          micGen++;
          micNode.port.postMessage({ type: 'reset', generation: micGen });
        }
        micRunning = true;
        micPending = false;
        workletLoaded = true;
        setMicStatus('工作中 @' + micCtx.sampleRate + 'Hz→8k (AudioWorklet)', '#6c6');
        console.log('[mic] AudioWorklet 已启动 @' + micCtx.sampleRate + 'Hz (worklet 无 DSP, 浏览器负责重采样)');
      }).catch(function (err) {
        URL.revokeObjectURL(url);
        micRunning = false; micPending = false;
        setMicStatus('AudioWorklet 加载失败: ' + (err && err.message ? err.message : err), '#e66');
        console.warn('[mic] AudioWorklet addModule 失败', err);
      });
    }).catch(function (err) {
      micRunning = false; micPending = false;
      setMicStatus('麦克风启动失败: ' + (err && err.name ? err.name : err), '#e66');
      console.warn('[mic] getUserMedia 失败', err);
    });
  }

  // ---- 发送 JSON 指令 ----
  var lastReauth = 0;   // 补发 auth 节流 (防认证持续失败时刷屏)
  function send(obj) {
    if (!ws || ws.readyState !== 1) return;
    // 刷新后会话重建, 前端 authed 可能尚未跟上服务端。命令若在此窗口发出会被
    // 服务端当作未认证丢弃。补发一次 auth: 服务端按帧顺序处理, auth 先于命令生效。
    // 节流 2s: 避免认证确实失败时每条命令都补发造成风暴。
    if (!authed && obj.t !== 'auth' && millisNow() - lastReauth > 2000) {
      var tk0 = localStorage.getItem(TOKEN_KEY);
      if (tk0) {
        lastReauth = millisNow();
        ws.send(JSON.stringify({ t: 'auth', token: tk0 }));
      }
    }
    ws.send(JSON.stringify(obj));
  }
  function millisNow() { return Date.now(); }

  // ---- UI 更新 ----
  function fmtMhz(hz) { return (hz / 1000000).toFixed(3); }
  function fmtMhz4(hz) { return (hz / 1000000).toFixed(4); }
  function updateUI() {
    // v1.55: 模拟屏已删除, 仅保留 PTT 大键/状态灯 (真实控件, 非 mock)
    elPtt.classList.toggle('tx', txActive);   // PTT 大键发射时变红
    elPttStatus.textContent = txActive ? 'TX' : 'RX';
    elPttStatus.className = 'ptt-status ' + (txActive ? 'tx' : 'rx');
  }

  // v1.48: 信道渲染/管理/录音 UI 函数已移除 (模块已从界面删除)

  // ---- 频率 ----
  function setFreq(hz) {
    curFreq = hz;
    updateUI();
    send({ t: 'set_freq', freq: hz });
  }

  // ---- WebSocket ----
  function startHeartbeat() {
    lastRx = Date.now();
    if (hbTimer) return;
    hbTimer = setInterval(function () {
      if (!ws || ws.readyState !== 1) return;
      if (Date.now() - lastRx > 12000) { try { ws.close(); } catch (e) {} return; }
      send({ t: 'ping' });
    }, 5000);
  }

  function connect() {
    var proto = location.protocol === 'https:' ? 'wss://' : 'ws://';
    ws = new WebSocket(proto + location.host + '/ws');
    ws.binaryType = 'arraybuffer';

    ws.onopen = function () {
      elWs.textContent = '已连接';
      startHeartbeat();
      var token = localStorage.getItem(TOKEN_KEY);
      if (token) { send({ t: 'auth', token: token }); }
      else { showLogin(); }
    };
    ws.onclose = function () {
      elWs.textContent = '已断开';
      authed = false;
      // 【健壮性】断联时复位本地 PTT 状态。服务端会话结束会 app_release_ptt
      // 松开电台, 但本页若正按着 PTT(txActive/pttHeld=true), 不复位会导致:
      //  1) worklet 继续对着断开的 WS 空发帧; 2) 重连后 UI 卡在 TX、RX 音频被
      //     `if (!txActive) playUlaws()` 挡掉 -> "重连后没声音"。
      // 断联时电台侧已由看门狗/会话兜底松开, 前端无条件回到 RX 态。
      if (txActive || pttHeld) {
        txActive = false;
        pttHeld = false;
        beginMicSession();   // 新代次: 丢弃断联前积压的帧
        updateUI();
        console.log('[ptt] 断联, 本地 PTT 状态已复位为 RX');
      }
      setTimeout(connect, 3000);
    };
    ws.onerror = function () { ws.close(); };

    ws.onmessage = function (ev) {
      lastRx = Date.now();
      if (typeof ev.data === 'string') {
        var msg;
        try { msg = JSON.parse(ev.data); } catch (e) { return; }
        handleText(msg);
      } else {
        // 二进制: RX 音频
        // [v1.68] 新帧头 0x80|seq(6bit), 旧帧头 0x01 仍兼容(回退期)。
        var u8 = new Uint8Array(ev.data);
        var seq = -1, pcm;
        if (u8.length > 1 && (u8[0] & 0x80) !== 0) {
          seq = u8[0] & 0x3F;              // 新格式: 高位置1, 低6位序号
          pcm = u8.subarray(1);
        } else if (u8[0] === 0x01 && u8.length > 1) {
          pcm = u8.subarray(1);            // 旧格式: 无序号
        } else {
          return;                          // 未知帧头, 丢弃(安全降级)
        }
        if (!txActive) playUlaws(pcm, seq);
      }
    };
  }

  // ---- 登录 ----
  function showLogin(errMsg) {
    var ov = $('login-overlay');
    if (!ov) return;
    var errEl = $('login-error');
    if (errEl && errMsg !== undefined) { errEl.textContent = errMsg || ''; errEl.style.display = errMsg ? 'block' : 'none'; }
    ov.style.display = 'flex';
    var inp = $('login-input');
    if (inp) setTimeout(function () { inp.focus(); }, 50);
  }
  function submitLogin() {
    var inp = $('login-input');
    var token = inp ? (inp.value || '').trim() : '';
    if (!token) { showLogin('请输入访问口令'); return; }
    localStorage.setItem(TOKEN_KEY, token);
    if (ws && ws.readyState === 1) send({ t: 'auth', token: token });
    else connect();
  }

  // ---- 真实屏幕镜像 (固件 0x0803 抓取电台 128×64 位图) ----
  // 缓存布局: 8 行带 × 128 字节; 每字节 = 同一列上 8 个垂直像素, bit0 在最上方。
  // v1.54 重绘优化(纯浏览器端, 不改协议/不占 ESP32):
  //   1) 4× 超采样 canvas (512×256) + 预渲染圆点精灵, 抗锯齿柔边, 字形圆润;
  //   2) 一次 ImageData 批量填充替代每像素 fillRect, 更快;
  //   3) 字形本身仍是电台点阵(改不了), 优化的是"点"的观感与对比度。
  // 注: 位图是电台物理屏的镜像 —— 物理屏显示什么这里就显示什么, 零字段定义。
  var lcdShown = false;
  var LCD_SS = 4;                         // 超采样倍率 (每逻辑像素 = 4×4 物理像素)
  var _lcdDot = null;                     // 预渲染的发光圆点 RGBA 精灵 (RGBA 数组)
  // v1.57 点阵饱满化: 4×4 格平均 alpha 目标 90%。r0=1.51/r1=3.4(span1.89):
  // 中心 255 / 4 边点 245 / 4 角点 173, 填充率≈90%, 点阵连成整片只留四角微暗层次。
  // (演进: v1.55 0.9/1.9=41% -> v1.56 1.45/2.5=78% -> v1.57 1.51/3.4=90%)
  function buildLcdDot() {
    var S = LCD_SS, half = S / 2;
    var dot = new Uint8ClampedArray(S * S * 4);
    for (var y = 0; y < S; y++) {
      for (var x = 0; x < S; x++) {
        var dx = x + 0.5 - half, dy = y + 0.5 - half;
        var dist = Math.sqrt(dx * dx + dy * dy);
        var a = dist <= 1.51 ? 255 : (dist >= 3.4 ? 0 : Math.round(255 * (3.4 - dist) / 1.89));
        var i = (y * S + x) * 4;
        dot[i] = 228; dot[i + 1] = 246; dot[i + 2] = 255; dot[i + 3] = a;  // 冷白青亮点
      }
    }
    return dot;
  }
  function renderLcd(msg) {
    var c = $('lcd-real');
    if (!c || !msg.b64) return;
    var bin;
    try { bin = atob(msg.b64); } catch (e) { return; }
    if (bin.length < 1024) return;
    // v1.56: 四周留 PAD 个逻辑像素底色边距, 点阵不再顶到 canvas 圆角被裁切;
    // 底色由近黑 (#0a1a2e) 提亮为呼应 WebUI accent 的深蓝 (#163658)。
    var S = LCD_SS, PAD = 3, W = (128 + PAD * 2) * S, H = (64 + PAD * 2) * S;
    if (c.width !== W) { c.width = W; c.height = H; }   // 防御: 尺寸被外部改动时纠正
    var ctx = c.getContext('2d');
    if (!_lcdDot) _lcdDot = buildLcdDot();
    var img = ctx.createImageData(W, H);
    var px = img.data;
    // 底色: 深蓝背光熄灭态 (一次性填满, 比逐像素 fillRect 快)
    for (var p = 0; p < px.length; p += 4) {
      px[p] = 22; px[p + 1] = 54; px[p + 2] = 88; px[p + 3] = 255;
    }
    var dot = _lcdDot;
    for (var line = 0; line < 8; line++) {
      for (var col = 0; col < 128; col++) {
        var b = bin.charCodeAt(line * 128 + col);
        if (!b) continue;
        var row = line * 8;
        for (var bit = 0; bit < 8; bit++) {
          if (!(b & (1 << bit))) continue;
          var ox = (col + PAD) * S, oy = (row + bit + PAD) * S;
          for (var dy = 0; dy < S; dy++) {
            for (var dx = 0; dx < S; dx++) {
              var si = (dy * S + dx) * 4, a = dot[si + 3];
              if (!a) continue;
              var di = ((oy + dy) * W + ox + dx) * 4;
              if (a === 255) {
                px[di] = dot[si]; px[di + 1] = dot[si + 1]; px[di + 2] = dot[si + 2];
              } else {
                // 柔边: 与底色线性混合
                px[di]     = (dot[si]     * a + px[di]     * (255 - a)) / 255;
                px[di + 1] = (dot[si + 1] * a + px[di + 1] * (255 - a)) / 255;
                px[di + 2] = (dot[si + 2] * a + px[di + 2] * (255 - a)) / 255;
              }
            }
          }
        }
      }
    }
    ctx.putImageData(img, 0, 0);
    if (!lcdShown) {
      lcdShown = true;
      var ld = $('lcd-loading');
      if (ld) ld.style.display = 'none';   // 首帧到位, 隐藏"读屏中"提示
    }
  }

  function handleText(msg) {
    switch (msg.t) {
      case 'auth_ok':
        authed = true;
        $('login-overlay').style.display = 'none';
        send({ t: 'get_state' });
        // 【诊断入口】URL 追加 ?ulawtone=1 打开页面: 认证后自动让固件发一次
        // μ-law 自检音 (8k 1kHz→μ-law→解码→上采样→I2S), 不需按 PTT/不碰 mic。
        // 听耳机: 干净→问题在浏览器采集/WS; 仍啸叫→问题在 μ-law/上采样固件段。
        if (/[?&]ulawtone=1/.test(location.search) && !window.__ulawtoneFired) {
          window.__ulawtoneFired = true;
          setTimeout(function () { send({ t: 'ulaw_tone', ms: 6000 }); }, 500);
        }
        // 【诊断入口】?diagptt=1: PTT 走 DIAG-ONLY 分支, 只切音频状态、不操作电台串口。
        // 用于把"浏览器 mic 发送链"和"电台 PTT 键控"两个变量分开:
        //   带此参数仍啸叫 -> 与电台操作无关, 在浏览器/设备音频链;
        //   带此参数不啸叫 -> 是电台 PTT 操作(串口/GPIO/RF)引入的干扰。
        if (/[?&]diagptt=1/.test(location.search) && !window.__diagPttSet) {
          window.__diagPttSet = true;
          send({ t: 'diag_audio_only', on: true });
          console.log('[diag] audio_only=on: PTT 不操作电台, 仅音频通路');
        }
        // 注意: 不在这里自动 read_channels —— 200 次 EEPROM 读会占用串口锁
        // 数分钟, 冻结状态广播/VFO 回读/按键响应。改为下拉或"管理"按需触发。
        break;
      case 'err':
        if (msg.msg === 'auth_fail') {
          localStorage.removeItem(TOKEN_KEY);
          elRadio.textContent = '未连接';
          showLogin('口令错误，请重试');
        }
        break;
      case 'state':
        // 网络模式随 WSS 状态 frame 下发, 不再单独 fetch /api/state ——
        // 设备端 MAX_TLS_CONNS=2, HTML+WSS 已占满, 第三条 HTTP 连接会被拒,
        // 这正是"刷新后要按好几次才能用"的根因。
        if (msg.netmode) elNet.textContent = msg.netmode;
        curFreq = msg.freq || curFreq;
        // 多标签页(HTTP+HTTPS 同时开着)时, 全局 trx 广播会把本页 PTT 按钮也
        // 同步成按下态, 导致本页 pointerup/leave 误发 set_ptt:false 松开
        // 别的标签页正按着的 PTT。本页一旦操作过 PTT(pttTouched)就只认自己的
        // 状态, 彻底不跟随全局广播 —— 否则 tap 模式下一点就被切成松开,
        // 表现为"按钮有反应但电台不动"。未操作过时才跟随广播做初始同步。
        // 【健壮性】服务端强制释放 PTT(看门狗/客户端断开)时, pttseq 会递增。
        // 这条通道优先级高于 pttTouched 多标签隔离: 电台已经松开, 本页必须
        // 无条件复位 TX 状态, 否则 UI 永久卡 TX、RX 音频被 `!txActive` 挡掉。
        if (typeof msg.pttseq === 'number') {
          if (lastPttSeq < 0) lastPttSeq = msg.pttseq;   // 首帧只记录基线
          else if (msg.pttseq !== lastPttSeq) {
            lastPttSeq = msg.pttseq;
            if (txActive || pttHeld) {
              txActive = false;
              pttHeld = false;
              beginMicSession();
              updateUI();
              console.log('[ptt] 服务端强制释放 PTT (看门狗/断联), 本地已复位为 RX');
            }
          }
        }
        if (!pttTouched && !pttHeld) txActive = msg.trx === 'TX';
        elRadio.textContent = msg.connected ? '已连接' : '未连接';
        radioConnected = !!msg.connected;
        // v1.55: 模拟屏已删除, RSSI/电池/SQL/VFO 指示全部由电台位图直接呈现
        updateUI();
        break;
      case 'lcd':
        renderLcd(msg);
        break;
      case 'hello':
        break;
      case 'auth_required':
        // 服务端会话已被重置(刷新/接管), 静默用本地 token 重新认证。
        // 若不处理, 前端 authed=true 但服务端丢弃所有命令 -> 按键看似无反应。
        var tk = localStorage.getItem(TOKEN_KEY);
        if (tk) send({ t: 'auth', token: tk });
        else showLogin();
        break;
      default: break;
    }
  }

  // v1.48: renderRecList / highlightSq 已移除 (对应模块已删除)

  // ---- 初始化 UI ----
  (function buildUI() {
    // 登录
    if ($('login-btn')) $('login-btn').onclick = submitLogin;
    if ($('login-input')) $('login-input').addEventListener('keydown', function (e) { if (e.key === 'Enter') submitLogin(); });
    // v1.48: 静噪按钮 0-9 生成已移除 (模块已删除)
    // RX 增益滑块 0~2 (步进0.1), 拖动实时下发 (节流80ms防命令风暴), 显示当前值
    (function bindRxGain() {
      var sl = $('rx-gain'), lb = $('rx-gain-value');
      if (!sl || !lb) return;
      var lastSend = 0;
      sl.oninput = function () {
        var g = parseFloat(sl.value);
        lb.textContent = g.toFixed(1) + '×';
        var now = Date.now();
        if (now - lastSend >= 80) {          // 节流: 拖动过程每80ms最多一条
          lastSend = now;
          send({ t: 'set_rxgain', g: g });
        }
      };
      // 松手时补发最终值 (确保节流丢掉的最后一次也落实)
      sl.onchange = function () { send({ t: 'set_rxgain', g: parseFloat(sl.value) }); };
    })();
    // PTT 模式
    document.querySelectorAll('.ptt-mode-btn').forEach(function (btn) {
      btn.onclick = function () {
        pttMode = btn.dataset.m;
        document.querySelectorAll('.ptt-mode-btn').forEach(function (b) { b.classList.remove('active'); });
        btn.classList.add('active');
      };
    });
  })();

  // ---- 事件绑定 ----
  // PTT 会话隔离: 每次按下/松开都开新代次, worklet 清空缓冲,
  // 主线程丢弃旧代次帧 (TX-5DR VoiceCaptureProcessor reset/generation)
  function beginMicSession() {
    micGen++;
    if (micNode) { try { micNode.port.postMessage({ type: 'reset', generation: micGen }); } catch (e) {} }
  }
  // PTT
  function pttDown(e) {
    if (e) e.preventDefault();
    pttTouched = true;   // 本页已接管自己的 PTT 状态, 不再被全局广播覆盖
    startMicWorklet();   // 第4步: AudioWorklet 采集 (渲染线程, 无突发灌帧)
    // 不用 authed/radioConnected 拦截: 刷新后这两个标志有竞态窗口会短暂为 false。
    // 服务端 set_ptt 自带 is_connected 判断; 未认证会回 auth_required 由 send() 兜底重认证。
    if (!ws || ws.readyState !== 1) return;
    if (pttMode === 'tap') {
      txActive = !txActive;   // 乐观更新: 音频帧早于状态广播, 固件在未发射时会丢弃
      pttHeld = txActive;
      updateUI();
      beginMicSession();      // 新代次: 丢弃按下前积压的旧帧
      send({ t: 'set_ptt', tx: txActive });
      return;
    }
    txActive = true;
    pttHeld = true;
    updateUI();
    beginMicSession();        // 新代次: 丢弃按下前积压的旧帧
    send({ t: 'set_ptt', tx: true });
  }
  function pttUp(e) {
    if (e) e.preventDefault();
    if (pttMode === 'tap') return;
    // 本页没在发射时, pointerup 可能是被全局广播同步出的假按下态, 不发松开
    if (!pttHeld) return;
    txActive = false;
    pttHeld = false;
    updateUI();
    beginMicSession();        // 松开也开新代次, 清空残留缓冲
    // 同 pttDown: 不用 authed/radioConnected 拦截, 避免刷新竞态窗口吞掉松开命令
    if (!ws || ws.readyState !== 1) return;
    send({ t: 'set_ptt', tx: false });
  }
  // PTT: pointer 统一鼠标/触摸; pointerleave/cancel 防止移出按钮卡在发射态
  elPtt.addEventListener('pointerdown', pttDown);
  elPtt.addEventListener('pointerup', pttUp);
  elPtt.addEventListener('pointerleave', pttUp);
  elPtt.addEventListener('pointercancel', pttUp);

  // 页面首次任意点击即预热麦克风权限 (避免第一次按 PTT 才弹权限框导致开头几句丢失)
  document.addEventListener('pointerdown', function warmup() {
    document.removeEventListener('pointerdown', warmup);
    startMicWorklet();
  });

  // ---- 实体键盘模拟: data-k=键码, 按下发对应键, 松开发 19(停止) ----
  var KEY_STOP = 19;
  // 不用 authed/radioConnected 拦截: 刷新后这两个标志有竞态窗口; 服务端 send_key 自带
  // is_connected 判断, 未认证由 send() 补发 auth + auth_required 回执兜底。
  function keyReady() { return ws && ws.readyState === 1; }
  document.querySelectorAll('[data-k]').forEach(function (el) {
    var code = parseInt(el.getAttribute('data-k'), 10);
    var release = function (e) {
      if (e) e.preventDefault();
      if (!el.classList.contains('pressed')) return;   // 防重复发停止
      el.classList.remove('pressed');
      send({ t: 'send_key', k: KEY_STOP });
    };
    var press = function (e) {
      if (e) e.preventDefault();
      if (!keyReady()) return;
      el.classList.add('pressed');
      send({ t: 'send_key', k: code });
    };
    el.addEventListener('pointerdown', press);
    el.addEventListener('pointerup', release);
    el.addEventListener('pointerleave', release);
    el.addEventListener('pointercancel', release);
    el.addEventListener('contextmenu', function (e) { e.preventDefault(); });
  });

  // v1.48: 信道下拉/管理/录音/WebUI静噪 事件绑定已移除 (模块已删除)

  // 重启设备按钮: POST /api/reboot, 固件延时 1.5s 重启 (不占 WSS 槽位)。
  (function () {
    var btn = document.getElementById('reboot-btn');
    if (!btn) return;
    btn.onclick = function () {
      if (!confirm('重启 ESP32？\n\n当前网页连接会断开，约 10 秒后重新打开本页即可。\nWiFi 设置不会丢失。\n\n确定继续吗？')) return;
      fetch('/api/reboot', { method: 'POST' }).catch(function () {});
      setTimeout(function () {
        document.body.innerHTML =
          '<div style="padding:50px 24px;text-align:center;font-family:-apple-system,\'Microsoft YaHei\',sans-serif;color:#0a5fa0">' +
          '<h2>设备正在重启…</h2>' +
          '<p style="color:#3a5a7a;line-height:1.9;font-size:14px">请稍候约 10 秒，<br>然后用同一地址重新打开本页。</p>' +
          '<button onclick="location.reload()" style="margin-top:18px;padding:10px 24px;background:var(--accent,#0a5fa0);color:#fff;border:none;border-radius:10px;font-size:15px;cursor:pointer">重新连接</button></div>';
      }, 400);
    };
  })();

  // 网络信息走 WSS 的 state 消息 (msg.netmode), 不再发 HTTP 请求占第 3 条 TLS 连接。
  // 页面卸载时主动关闭 WSS, 让设备端 s_active 立即释放 —— 否则刷新时旧连接
  // 未释放, 新页面拿不到槽位, 表现为"刷新好几次才能连上"。
  window.addEventListener('pagehide', function () {
    try { if (ws) ws.close(); } catch (e) {}
  });
  window.addEventListener('beforeunload', function () {
    try { if (ws) ws.close(); } catch (e) {}
  });

  updateUI();
  connect();
})();
