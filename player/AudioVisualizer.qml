import QtQuick
import qs.Ui as Ui
import "../theme" as SwampTheme
import "../ui" as UI

// Next-level live audio visualizer fed from the daemon's real-time PipeWire PCM tap.
// Two integrated variants sharing the same visual identity across all views and sizes:
//   - "ambient"  : luminous backdrop layer clipped cleanly to the frosted-glass card
//   - "showcase" : full-height 212px stage alongside CD Wheel & Cover Flow
// Three modes (consistent in every view):
//   - "spectrum" : multi-tone gradient bars with luminous bloom, floating peak sparks, and glass reflection
//   - "waveform" : 3-layer phase-drifting liquid aurora oscilloscope ribbons with glowing core filament
//   - "radial"   : slowly rotating celestial corona (bass bloom + smooth polar wave ring + 48 glowing rays)
Item {
  id: root

  property var svc: null
  property string variant: "ambient"     // "ambient" | "showcase"
  property string mode: "spectrum"       // "spectrum" | "waveform" | "radial"
  property bool calmMotion: false
  property real cardRadius: 16
  property real focalY: -1               // vertical anchor for ambient radial corona

  signal cycleModeRequested()
  signal switchShowcaseRequested()

  readonly property bool isShowcase: variant === "showcase"
  readonly property bool isRadial: isShowcase && mode === "radial"
  readonly property bool playing: !!svc && svc.playing && !svc.buffering
  readonly property var rawBars: (svc && Array.isArray(svc.visualizerBars)) ? svc.visualizerBars : []
  readonly property var rawWave: (svc && Array.isArray(svc.visualizerWave)) ? svc.visualizerWave : []

  // Smooth 60 fps interpolated state (runs only while playing or settling to zero)
  property var dispBars: [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]
  property var peakCaps: [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]
  property var peakVel:  [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]
  property var dispWave: [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]
  property real energy: 0
  property real bassEnergy: 0
  property real phase: 0
  property real radialAngle: 0

  readonly property string tipText: {
    if (mode === "spectrum") return SwampTheme.Strings.t("player.switchWaveform")
    if (mode === "waveform") return SwampTheme.Strings.t("player.switchRadial")
    return SwampTheme.Strings.t("player.switchSpectrum")
  }

  activeFocusOnTab: isShowcase && visible
  Accessible.role: isShowcase ? Accessible.Button : Accessible.Graphic
  Accessible.name: isShowcase ? tipText : SwampTheme.Strings.t("settings.appearance.visualizer")

  Keys.onReturnPressed: function(event) {
    if (!root.isShowcase) return
    root.cycleModeRequested()
    event.accepted = true
  }
  Keys.onEnterPressed: function(event) {
    if (!root.isShowcase) return
    root.cycleModeRequested()
    event.accepted = true
  }
  Keys.onSpacePressed: function(event) {
    if (!root.isShowcase) return
    root.cycleModeRequested()
    event.accepted = true
  }

  function stepAnimation() {
    const attack = root.calmMotion ? 0.16 : 0.36
    const release = root.calmMotion ? 0.08 : 0.14
    const gravity = root.calmMotion ? 0.0005 : 0.0011
    const gainScale = root.calmMotion ? 0.84 : 1.0

    let maxE = 0
    let bassSum = 0
    for (let i = 0; i < 24; i++) {
      const target = (i < rawBars.length ? Math.max(0, Math.min(1, Number(rawBars[i]) / 100.0)) : 0) * gainScale
      const cur = dispBars[i] || 0
      const next = cur + (target - cur) * (target > cur ? attack : release)
      dispBars[i] = next < 0.002 ? 0 : next
      if (dispBars[i] > maxE) maxE = dispBars[i]
      if (i < 5) bassSum += dispBars[i]

      // Gravity-accelerated peak-hold sparks
      const cap = peakCaps[i] || 0
      if (dispBars[i] >= cap) {
        peakCaps[i] = dispBars[i]
        peakVel[i] = -0.0015 // tiny hang before falling
      } else {
        peakVel[i] = (peakVel[i] || 0) + gravity
        const fallen = cap - Math.max(0, peakVel[i])
        peakCaps[i] = fallen < 0.003 ? 0 : fallen
      }
      if (peakCaps[i] > maxE) maxE = peakCaps[i]
    }

    for (let j = 0; j < 32; j++) {
      const targetW = (j < rawWave.length ? Math.max(0, Math.min(1, Number(rawWave[j]) / 100.0)) : 0) * gainScale
      const curW = dispWave[j] || 0
      const nextW = curW + (targetW - curW) * (targetW > curW ? attack : release)
      dispWave[j] = nextW < 0.002 ? 0 : nextW
      if (dispWave[j] > maxE) maxE = dispWave[j]
    }

    const targetBass = bassSum / 5.0
    bassEnergy = bassEnergy + (targetBass - bassEnergy) * (targetBass > bassEnergy ? 0.35 : 0.14)
    energy = maxE

    // Organic time drift for liquid waves & celestial corona rotation
    const speedScale = root.calmMotion ? 0.45 : 1.0
    if (root.playing || energy > 0.004) {
      phase = (phase + (0.042 + bassEnergy * 0.095) * speedScale) % (Math.PI * 200)
      radialAngle = (radialAngle + (0.0035 + bassEnergy * 0.009) * speedScale) % (Math.PI * 2)
    }

    canvas.requestPaint()
  }

  Timer {
    id: animTimer
    interval: 16
    repeat: true
    running: root.visible && (root.playing || root.energy > 0.002)
    onTriggered: root.stepAnimation()
  }

  onVisibleChanged: if (visible) canvas.requestPaint()
  onModeChanged: canvas.requestPaint()
  onRawBarsChanged: {
    if (visible && !animTimer.running) stepAnimation()
  }

  // Subtle focus ring in showcase mode
  Rectangle {
    visible: root.isShowcase && root.activeFocus
    anchors.fill: parent
    radius: 12
    color: "transparent"
    border.width: 2
    border.color: SwampTheme.Palette.accent
  }

  Canvas {
    id: canvas
    anchors.fill: parent
    antialiasing: true

    readonly property color accentColor: SwampTheme.Palette.accent
    readonly property color textColor: SwampTheme.Palette.text
    onAccentColorChanged: requestPaint()
    onTextColorChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()

    // Harmonious hue-shifted palette derived from the active album/theme accent
    function shiftHue(c, deg, lightDelta) {
      const r = c.r, g = c.g, b = c.b
      const max = Math.max(r, g, b), min = Math.min(r, g, b)
      let h = 0, s = 0
      let l = (max + min) * 0.5
      if (max !== min) {
        const d = max - min
        s = l > 0.5 ? d / (2 - max - min) : d / (max + min)
        if (max === r) h = ((g - b) / d + (g < b ? 6 : 0)) / 6
        else if (max === g) h = ((b - r) / d + 2) / 6
        else h = ((r - g) / d + 4) / 6
      }
      h = (h + deg / 360.0 + 1.0) % 1.0
      s = Math.min(1.0, Math.max(0.35, s * 1.12))
      l = Math.min(0.86, Math.max(0.32, l + (lightDelta || 0)))

      function hue2rgb(p, q, t) {
        if (t < 0) t += 1
        if (t > 1) t -= 1
        if (t < 1 / 6) return p + (q - p) * 6 * t
        if (t < 1 / 2) return q
        if (t < 2 / 3) return p + (q - p) * (2 / 3 - t) * 6
        return p
      }
      const q = l < 0.5 ? l * (1 + s) : l + s - l * s
      const p = 2 * l - q
      return { r: hue2rgb(p, q, h + 1 / 3), g: hue2rgb(p, q, h), b: hue2rgb(p, q, h - 1 / 3) }
    }

    function lerpRgb(c1, c2, t) {
      return {
        r: c1.r + (c2.r - c1.r) * t,
        g: c1.g + (c2.g - c1.g) * t,
        b: c1.b + (c2.b - c1.b) * t
      }
    }

    function rgba(c, a) {
      return "rgba(" + Math.round(c.r * 255) + "," + Math.round(c.g * 255) + "," + Math.round(c.b * 255) + "," + Math.max(0, Math.min(1, a)).toFixed(3) + ")"
    }

    function hotTip(c, boost) {
      const t = Math.max(0, Math.min(1, boost))
      return {
        r: c.r + (1 - c.r) * t,
        g: c.g + (1 - c.g) * t,
        b: c.b + (1 - c.b) * t
      }
    }

    function clipRoundedRect(ctx, w, h, r) {
      ctx.beginPath()
      ctx.moveTo(r, 0)
      ctx.lineTo(w - r, 0)
      ctx.quadraticCurveTo(w, 0, w, r)
      ctx.lineTo(w, h - r)
      ctx.quadraticCurveTo(w, h, w - r, h)
      ctx.lineTo(r, h)
      ctx.quadraticCurveTo(0, h, 0, h - r)
      ctx.lineTo(0, r)
      ctx.quadraticCurveTo(0, 0, r, 0)
      ctx.closePath()
      ctx.clip()
    }

    function strokeSmoothCurve(ctx, pts) {
      if (pts.length < 2) return
      ctx.moveTo(pts[0].x, pts[0].y)
      for (let i = 0; i < pts.length - 1; i++) {
        const p0 = pts[i]
        const p1 = pts[i + 1]
        const mx = (p0.x + p1.x) * 0.5
        const my = (p0.y + p1.y) * 0.5
        ctx.quadraticCurveTo(p0.x, p0.y, mx, my)
      }
      const last = pts[pts.length - 1]
      ctx.lineTo(last.x, last.y)
    }

    function traceClosedSmoothLoop(ctx, pts) {
      const len = pts.length
      if (len < 3) return
      const startMx = (pts[len - 1].x + pts[0].x) * 0.5
      const startMy = (pts[len - 1].y + pts[0].y) * 0.5
      ctx.moveTo(startMx, startMy)
      for (let i = 0; i < len; i++) {
        const p0 = pts[i]
        const p1 = pts[(i + 1) % len]
        const mx = (p0.x + p1.x) * 0.5
        const my = (p0.y + p1.y) * 0.5
        ctx.quadraticCurveTo(p0.x, p0.y, mx, my)
      }
      ctx.closePath()
    }

    // ---- Shared Spectrum Renderer (ambient & showcase) --------------------
    function drawSpectrum(ctx, w, h, showcase) {
      const ac = accentColor
      const cWarm = shiftHue(ac, 42, 0.06)
      const cCool = shiftHue(ac, -32, 0.02)
      const n = 24
      const padX = showcase ? 10 : 12
      const usableW = w - padX * 2
      const gap = showcase ? 4 : 4
      const barW = Math.max(4, (usableW - gap * (n - 1)) / n)
      const baseline = showcase ? Math.round(h * 0.76) : h
      const maxBarH = showcase ? (baseline - 16) : (h * 0.44)
      const reflMaxH = showcase ? (h - baseline - 6) : 0
      const alphaScale = showcase ? 1.0 : 0.46

      // Bass-reactive ambient floor glow (elliptical & strictly bounded inside canvas so no rectangular edge appears)
      const maxGlowY = showcase ? Math.min(baseline - 4, h - baseline - 2) : maxBarH
      if (maxGlowY > 4) {
        ctx.save()
        ctx.translate(w * 0.5, baseline)
        ctx.scale((w * 0.48) / maxGlowY, 1.0)
        const floorGlow = ctx.createRadialGradient(0, 0, 2, 0, 0, maxGlowY)
        floorGlow.addColorStop(0.0, rgba(ac, (0.14 + 0.18 * root.bassEnergy) * alphaScale))
        floorGlow.addColorStop(0.55, rgba(cWarm, (0.04 + 0.08 * root.bassEnergy) * alphaScale))
        floorGlow.addColorStop(1.0, rgba(ac, 0.0))
        ctx.fillStyle = floorGlow
        ctx.beginPath()
        ctx.arc(0, 0, maxGlowY, 0, Math.PI * 2)
        ctx.fill()
        ctx.restore()
      }

      if (showcase) {
        const hGrad = ctx.createLinearGradient(padX, 0, padX + usableW, 0)
        hGrad.addColorStop(0.0, rgba(cCool, 0.0))
        hGrad.addColorStop(0.2, rgba(ac, 0.22 + 0.22 * root.bassEnergy))
        hGrad.addColorStop(0.5, rgba(hotTip(ac, 0.5), 0.32 + 0.25 * root.bassEnergy))
        hGrad.addColorStop(0.8, rgba(cWarm, 0.22 + 0.22 * root.bassEnergy))
        hGrad.addColorStop(1.0, rgba(cWarm, 0.0))
        ctx.fillStyle = hGrad
        ctx.fillRect(padX, baseline, usableW, 1.5)
      }

      for (let i = 0; i < n; i++) {
        const t = i / (n - 1)
        const v = root.dispBars[i] || 0
        const cap = root.peakCaps[i] || 0
        const x = padX + i * (barW + gap)
        const bh = Math.max(3, v * maxBarH)
        const r = Math.min(barW * 0.48, 4.5)
        const barColor = t < 0.5 ? lerpRgb(cCool, ac, t * 2) : lerpRgb(ac, cWarm, (t - 0.5) * 2)
        const tipColor = hotTip(barColor, 0.35 + 0.45 * v)

        // Soft luminous bloom behind energetic bars
        if (v > 0.14) {
          ctx.fillStyle = rgba(barColor, (0.14 * v) * alphaScale)
          ctx.beginPath()
          ctx.roundedRect(x - 2, baseline - bh - 2, barW + 4, bh + 2, r + 2, r + 2)
          ctx.fill()
        }

        // Rich multi-stop bar gradient
        const barGrad = ctx.createLinearGradient(0, baseline - bh, 0, baseline)
        barGrad.addColorStop(0.0, rgba(tipColor, (0.96) * alphaScale))
        barGrad.addColorStop(0.28, rgba(barColor, (0.82) * alphaScale))
        barGrad.addColorStop(0.75, rgba(barColor, (0.42) * alphaScale))
        barGrad.addColorStop(1.0, rgba(barColor, (0.10) * alphaScale))
        ctx.fillStyle = barGrad
        ctx.beginPath()
        ctx.roundedRect(x, baseline - bh, barW, bh, r, r)
        ctx.fill()

        // Crisp luminous top edge highlight
        if (v > 0.05) {
          ctx.fillStyle = rgba(hotTip(barColor, 0.7), (0.75 * v) * alphaScale)
          ctx.beginPath()
          ctx.roundedRect(x + 0.5, baseline - bh, Math.max(2, barW - 1), Math.min(3, bh), r, r)
          ctx.fill()
        }

        // Floating gravity peak-hold spark
        if (cap > 0.03) {
          const capY = Math.max(4, baseline - Math.max(bh + 4, cap * maxBarH + 4))
          ctx.fillStyle = rgba(hotTip(barColor, 0.65), (0.35 + 0.60 * cap) * alphaScale)
          ctx.beginPath()
          ctx.roundedRect(x, capY, barW, 2.5, 1.25, 1.25)
          ctx.fill()
        }

        // Showcase glass reflection
        if (showcase && v > 0.02) {
          const rh = Math.max(2, v * reflMaxH * 0.9)
          const reflGrad = ctx.createLinearGradient(0, baseline + 2, 0, baseline + 2 + rh)
          reflGrad.addColorStop(0.0, rgba(barColor, 0.30))
          reflGrad.addColorStop(0.55, rgba(barColor, 0.10))
          reflGrad.addColorStop(1.0, rgba(barColor, 0.0))
          ctx.fillStyle = reflGrad
          ctx.beginPath()
          ctx.roundedRect(x, baseline + 2, barW, rh, r, r)
          ctx.fill()
        }
      }
    }

    // ---- Shared Liquid Aurora Waveform Renderer (ambient & showcase) ------
    function drawWaveform(ctx, w, h, showcase) {
      const ac = accentColor
      const cWarm = shiftHue(ac, 46, 0.05)
      const cCool = shiftHue(ac, -38, 0.04)
      const n = 32
      const padX = showcase ? 12 : 0
      const usableW = w - padX * 2
      const cy = showcase ? (h * 0.50) : (h * 0.62)
      const maxAmp = showcase ? (h * 0.40) : (h * 0.26)
      const alphaScale = showcase ? 1.0 : 0.64

      // Bass-reactive elliptical nebula aura strictly bounded inside the canvas (zero rectangular edge)
      const auraRx = w * 0.46
      const auraRy = Math.min(cy - 2, h - cy - 2) * (0.78 + 0.18 * root.bassEnergy)
      if (auraRx > 4 && auraRy > 4) {
        ctx.save()
        ctx.translate(w * 0.5, cy)
        ctx.scale(auraRx / auraRy, 1.0)
        const aura = ctx.createRadialGradient(0, 0, 2, 0, 0, auraRy)
        aura.addColorStop(0.0, rgba(ac, (0.14 + 0.18 * root.bassEnergy) * alphaScale))
        aura.addColorStop(0.55, rgba(cCool, (0.05 + 0.08 * root.bassEnergy) * alphaScale))
        aura.addColorStop(1.0, rgba(ac, 0.0))
        ctx.fillStyle = aura
        ctx.beginPath()
        ctx.arc(0, 0, auraRy, 0, Math.PI * 2)
        ctx.fill()
        ctx.restore()
      }

      // 3 phase-drifting harmonic ribbons: Back (cool), Main (accent), Front (warm/hot core)
      const layers = [
        { col: cCool, phaseMul: -0.75, freq: 2.2, scale: 0.72, fillA: 0.22, strokeA: 0.40, lw: 1.4, shift: 1.3 },
        { col: ac,    phaseMul:  1.00, freq: 3.1, scale: 1.00, fillA: 0.30, strokeA: 0.82, lw: 2.0, shift: 0.0 },
        { col: cWarm, phaseMul:  1.45, freq: 4.3, scale: 0.58, fillA: 0.24, strokeA: 0.90, lw: 1.5, shift: 2.5 }
      ]

      for (let l = 0; l < layers.length; l++) {
        const ly = layers[l]
        const topPts = []
        const botPts = []
        for (let i = 0; i < n; i++) {
          const t = i / (n - 1)
          const x = padX + t * usableW
          const v = root.dispWave[i] || 0
          const env = Math.sin(t * Math.PI)
          const envPow = Math.pow(env, 0.72)
          const carrier = 0.68 + 0.32 * Math.sin(t * Math.PI * ly.freq + root.phase * ly.phaseMul + ly.shift)
          const drift = Math.sin(t * Math.PI * 2.0 + root.phase * ly.phaseMul * 0.6 + ly.shift) * maxAmp * 0.14 * (0.2 + root.energy) * env
          const amp = Math.max(1.5, v * envPow * carrier * ly.scale * maxAmp)
          topPts.push({ x: x, y: cy + drift - amp })
          botPts.push({ x: x, y: cy + drift + amp })
        }

        // Translucent filled ribbon
        ctx.beginPath()
        strokeSmoothCurve(ctx, topPts)
        for (let i = botPts.length - 1; i >= 0; i--) ctx.lineTo(botPts[i].x, botPts[i].y)
        ctx.closePath()
        const grad = ctx.createLinearGradient(0, cy - maxAmp, 0, cy + maxAmp)
        grad.addColorStop(0.0, rgba(ly.col, ly.fillA * alphaScale))
        grad.addColorStop(0.5, rgba(ly.col, ly.fillA * 0.32 * alphaScale))
        grad.addColorStop(1.0, rgba(ly.col, ly.fillA * alphaScale))
        ctx.fillStyle = grad
        ctx.fill()

        // Soft bloom stroke
        ctx.beginPath()
        strokeSmoothCurve(ctx, topPts)
        ctx.strokeStyle = rgba(ly.col, ly.strokeA * 0.28 * alphaScale)
        ctx.lineWidth = ly.lw + 3.5
        ctx.stroke()

        // Crisp luminous crest stroke
        const crestCol = (l === 2) ? hotTip(ly.col, 0.55) : hotTip(ly.col, 0.25)
        ctx.beginPath()
        strokeSmoothCurve(ctx, topPts)
        ctx.strokeStyle = rgba(crestCol, (root.energy > 0.01 ? ly.strokeA : 0.14) * alphaScale)
        ctx.lineWidth = ly.lw
        ctx.stroke()

        // Subtle lower mirror stroke
        ctx.beginPath()
        strokeSmoothCurve(ctx, botPts)
        ctx.strokeStyle = rgba(ly.col, (root.energy > 0.01 ? ly.strokeA * 0.52 : 0.08) * alphaScale)
        ctx.lineWidth = Math.max(1.0, ly.lw - 0.5)
        ctx.stroke()
      }
    }

    // ---- Shared Celestial Radial Corona Renderer (ambient & showcase) -----
    function drawRadial(ctx, w, h, showcase) {
      const ac = accentColor
      const cWarm = shiftHue(ac, 44, 0.06)
      const cCool = shiftHue(ac, -34, 0.04)
      const isFullAmbient = !showcase && root.focalY > 0 && h > 260
      const cx = w * 0.5
      const cy = showcase ? (h * 0.5) : (isFullAmbient ? root.focalY : (h * 0.5))
      const innerR = showcase ? 52 : (isFullAmbient ? 84 : Math.min(w, h) * 0.20)
      const maxRay = showcase ? (Math.min(w, h) * 0.5 - innerR - 8) : (isFullAmbient ? 86 : Math.min(w, h) * 0.32)
      const alphaScale = showcase ? 1.0 : 0.72
      const rays = 48

      // 1. Bass-pulsing multi-tone radial bloom (strictly bounded inside showcase height so no box edge clips)
      const maxSafeBloom = showcase ? (Math.min(w, h) * 0.49) : (innerR + maxRay * 1.2)
      const bloomR = Math.min(maxSafeBloom, innerR + maxRay * (0.62 + 0.48 * root.bassEnergy))
      const bloom = ctx.createRadialGradient(cx, cy, innerR * 0.45, cx, cy, bloomR)
      bloom.addColorStop(0.0, rgba(hotTip(ac, 0.3), (0.24 + 0.22 * root.bassEnergy) * alphaScale))
      bloom.addColorStop(0.55, rgba(cWarm, (0.10 + 0.12 * root.bassEnergy) * alphaScale))
      bloom.addColorStop(1.0, rgba(cCool, 0.0))
      ctx.fillStyle = bloom
      ctx.beginPath()
      ctx.arc(cx, cy, bloomR, 0, Math.PI * 2)
      ctx.fill()

      // 2. Smooth closed polar corona wave (organic liquid energy ring)
      const loopPts = []
      const loopBackPts = []
      for (let i = 0; i < rays; i++) {
        const halfIdx = i < 24 ? i : (47 - i)
        const v = root.dispBars[halfIdx] || 0
        const vPrev = root.dispBars[Math.max(0, halfIdx - 1)] || 0
        const vNext = root.dispBars[Math.min(23, halfIdx + 1)] || 0
        const sm = v * 0.55 + (vPrev + vNext) * 0.225
        const angle = (i / rays) * Math.PI * 2 - Math.PI * 0.5 + root.radialAngle
        const rFront = innerR + 4 + sm * maxRay * 0.82
        loopPts.push({ x: cx + Math.cos(angle) * rFront, y: cy + Math.sin(angle) * rFront })

        const angleBack = angle - root.radialAngle * 2.2
        const rBack = innerR + 2 + sm * maxRay * 0.58
        loopBackPts.push({ x: cx + Math.cos(angleBack) * rBack, y: cy + Math.sin(angleBack) * rBack })
      }

      // Secondary counter-rotating harmonic corona
      ctx.beginPath()
      traceClosedSmoothLoop(ctx, loopBackPts)
      ctx.fillStyle = rgba(cCool, (0.14 + 0.14 * root.energy) * alphaScale)
      ctx.fill()
      ctx.strokeStyle = rgba(cCool, (0.24 + 0.36 * root.energy) * alphaScale)
      ctx.lineWidth = 1.4
      ctx.stroke()

      // Primary luminous liquid corona
      ctx.beginPath()
      traceClosedSmoothLoop(ctx, loopPts)
      const coronaGrad = ctx.createRadialGradient(cx, cy, innerR, cx, cy, innerR + maxRay)
      coronaGrad.addColorStop(0.0, rgba(ac, 0.26 * alphaScale))
      coronaGrad.addColorStop(0.65, rgba(cWarm, 0.14 * alphaScale))
      coronaGrad.addColorStop(1.0, rgba(cWarm, 0.02 * alphaScale))
      ctx.fillStyle = coronaGrad
      ctx.fill()

      ctx.strokeStyle = rgba(hotTip(ac, 0.4), (0.34 + 0.48 * root.energy) * alphaScale)
      ctx.lineWidth = showcase ? 2.0 : 1.6
      ctx.stroke()

      // 3. 48 spectral rays + glowing pearl peak tips
      ctx.lineCap = "round"
      for (let i = 0; i < rays; i++) {
        const halfIdx = i < 24 ? i : (47 - i)
        const t = halfIdx / 23.0
        const v = root.dispBars[halfIdx] || 0
        const cap = root.peakCaps[halfIdx] || 0
        const angle = (i / rays) * Math.PI * 2 - Math.PI * 0.5 + root.radialAngle
        const cosA = Math.cos(angle)
        const sinA = Math.sin(angle)
        const rayCol = t < 0.5 ? lerpRgb(cCool, ac, t * 2) : lerpRgb(ac, cWarm, (t - 0.5) * 2)
        const len = 4 + v * maxRay
        const x0 = cx + cosA * (innerR + 3)
        const y0 = cy + sinA * (innerR + 3)
        const x1 = cx + cosA * (innerR + 3 + len)
        const y1 = cy + sinA * (innerR + 3 + len)

        // Soft bloom pass for energetic rays
        if (v > 0.18) {
          ctx.beginPath()
          ctx.moveTo(x0, y0)
          ctx.lineTo(x1, y1)
          ctx.strokeStyle = rgba(rayCol, (0.18 * v) * alphaScale)
          ctx.lineWidth = showcase ? 6.5 : 5.0
          ctx.stroke()
        }

        // Crisp core ray
        ctx.beginPath()
        ctx.moveTo(x0, y0)
        ctx.lineTo(x1, y1)
        ctx.strokeStyle = rgba(hotTip(rayCol, 0.25 + 0.45 * v), (0.24 + 0.72 * v) * alphaScale)
        ctx.lineWidth = showcase ? 2.8 : 2.2
        ctx.stroke()

        // Orbiting luminous peak pearl
        if (cap > 0.08) {
          const pr = innerR + 6 + Math.max(len + 2, cap * maxRay + 3)
          ctx.fillStyle = rgba(hotTip(rayCol, 0.75), (0.45 + 0.50 * cap) * alphaScale)
          ctx.beginPath()
          ctx.arc(cx + cosA * pr, cy + sinA * pr, showcase ? 1.8 : 1.4, 0, Math.PI * 2)
          ctx.fill()
        }
      }

      // 4. Inner luminous halo ring around the disc / artwork
      ctx.beginPath()
      ctx.arc(cx, cy, innerR + 1, 0, Math.PI * 2)
      ctx.strokeStyle = rgba(hotTip(ac, 0.45), (0.28 + 0.42 * root.bassEnergy) * alphaScale)
      ctx.lineWidth = showcase ? 2.0 : 1.5
      ctx.stroke()
    }

    onPaint: {
      const ctx = getContext("2d")
      if (!ctx || width <= 0 || height <= 0) return
      ctx.clearRect(0, 0, width, height)

      ctx.save()
      if (!root.isShowcase) {
        clipRoundedRect(ctx, width, height, root.cardRadius)
      }

      if (root.mode === "waveform") {
        drawWaveform(ctx, width, height, root.isShowcase)
      } else if (root.mode === "radial") {
        drawRadial(ctx, width, height, root.isShowcase)
      } else {
        drawSpectrum(ctx, width, height, root.isShowcase)
      }

      ctx.restore()
    }
  }

  // Centered spinning album disc for Radial showcase mode
  Item {
    visible: root.isRadial
    anchors.centerIn: parent
    width: 96
    height: 96

    Item {
      anchors.fill: parent

      RotationAnimator on rotation {
        from: 0
        to: 360
        duration: 18000
        loops: Animation.Infinite
        running: root.isRadial && root.visible && root.playing && !root.calmMotion
      }

      UI.RoundedArt {
        anchors.fill: parent
        circle: true
        source: root.svc ? root.svc.trackThumb : ""
        glyph: "note"
      }
    }
  }

  // Subtle mode indicator pill in the top-left of Showcase mode on hover
  Rectangle {
    visible: root.isShowcase && area.containsMouse
    anchors.top: parent.top
    anchors.left: parent.left
    anchors.margins: 6
    width: modeLabel.implicitWidth + 14
    height: 20
    radius: 10
    color: SwampTheme.Palette.fillHover
    border.width: 1
    border.color: SwampTheme.Palette.hairline

    UI.CrispText {
      id: modeLabel
      anchors.centerIn: parent
      text: root.mode === "waveform"
        ? SwampTheme.Strings.t("settings.appearance.visualizerWaveform")
        : (root.mode === "radial"
          ? SwampTheme.Strings.t("settings.appearance.visualizerRadial")
          : SwampTheme.Strings.t("settings.appearance.visualizerSpectrum"))
      role: "caption"
      font.pixelSize: 10
      font.weight: Font.Bold
      color: SwampTheme.Palette.secondary
    }
  }

  MouseArea {
    id: area
    visible: root.isShowcase
    anchors.fill: parent
    hoverEnabled: true
    acceptedButtons: Qt.LeftButton | Qt.RightButton
    cursorShape: Qt.PointingHandCursor
    onClicked: function(mouse) {
      if (mouse.button === Qt.RightButton) root.switchShowcaseRequested()
      else root.cycleModeRequested()
    }
  }

  Ui.PanelToolTip {
    visible: root.isShowcase && area.containsMouse
    text: root.tipText
    delay: 500
  }
}
