import QtQuick

// Samples the dominant vibrant hue from album artwork using a 12-hue-family histogram,
// lifting dark hues so they remain legible on dark surfaces.
Item {
  id: root

  property string source: ""
  property color color: "transparent"
  property real brightness: 0
  readonly property bool valid: color.a > 0
  readonly property color vivid: valid ? liftToRead(color) : "transparent"

  function luminance(c) {
    return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b
  }

  function liftToRead(c) {
    const hue = c.hslHue < 0 ? 0 : c.hslHue
    const sat = Math.max(0.62, Math.min(0.90, c.hslSaturation * 1.3))
    let light = Math.max(0.48, Math.min(0.60, c.hslLightness))
    let out = Qt.hsla(hue, sat, light, 1)
    while (luminance(out) < 0.30 && light < 0.78) {
      light += 0.02
      out = Qt.hsla(hue, sat, light, 1)
    }
    return out
  }

  width: 1
  height: 1
  clip: true
  opacity: 0.01

  Canvas {
    id: sampler
    width: 24
    height: 24
    property string pending: ""

    function sample(url) {
      if (!url) {
        root.color = "transparent"
        root.brightness = 0
        pending = ""
        return
      }
      pending = url
      if (isImageLoaded(url)) requestPaint()
      else loadImage(url)
    }

    onImageLoaded: requestPaint()
    onAvailableChanged: if (available && pending) requestPaint()

    onPaint: {
      const url = pending
      if (!url || !isImageLoaded(url)) return
      const ctx = getContext("2d")
      ctx.clearRect(0, 0, width, height)
      ctx.drawImage(url, 0, 0, width, height)
      const px = ctx.getImageData(0, 0, width, height).data
      ctx.clearRect(0, 0, width, height)
      unloadImage(url)
      pending = ""

      const buckets = []
      const soft = []
      for (let k = 0; k < 12; k++) {
        buckets.push({ w: 0, r: 0, g: 0, b: 0 })
        soft.push({ w: 0, r: 0, g: 0, b: 0 })
      }
      let lumSum = 0
      let count = 0
      let colourful = 0
      let tinted = 0

      for (let i = 0; i < px.length; i += 4) {
        if (px[i + 3] < 128) continue
        const r = px[i] / 255
        const g = px[i + 1] / 255
        const b = px[i + 2] / 255
        const max = Math.max(r, g, b)
        const min = Math.min(r, g, b)
        const v = max
        const s = max > 0 ? (max - min) / max : 0
        lumSum += 0.2126 * r + 0.7152 * g + 0.0722 * b
        count++
        if (s < 0.10 || v < 0.16 || v > 0.98) continue
        const d = max - min
        let h = 0
        if (max === r) h = ((g - b) / d) % 6
        else if (max === g) h = (b - r) / d + 2
        else h = (r - g) / d + 4
        h = (h * 60 + 360) % 360
        const w = s * s * (0.4 + v)
        const tint = soft[Math.floor(h / 30) % 12]
        tint.w += w; tint.r += r * w; tint.g += g * w; tint.b += b * w
        tinted++
        if (s < 0.22) continue
        const bucket = buckets[Math.floor(h / 30) % 12]
        bucket.w += w; bucket.r += r * w; bucket.g += g * w; bucket.b += b * w
        colourful++
      }

      root.brightness = count > 0 ? lumSum / count : 0
      const pool = colourful >= count * 0.04 ? buckets : tinted >= count * 0.08 ? soft : null
      if (!pool) { root.color = "transparent"; return }

      let best = null
      for (let k = 0; k < 12; k++) {
        if (!best || pool[k].w > best.w) best = pool[k]
      }
      if (!best || best.w <= 0) { root.color = "transparent"; return }
      root.color = Qt.rgba(best.r / best.w, best.g / best.w, best.b / best.w, 1)
    }
  }

  onSourceChanged: sampler.sample(source)
  Component.onCompleted: sampler.sample(source)
}
