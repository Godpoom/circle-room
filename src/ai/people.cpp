#include "ai/people.h"

#include <algorithm>
#include <cmath>

#include "ai/cache.h"
#include "ai/clip_model.h"

namespace ai {

// Colours of a rectangle as shares: how much of each hue, and dark / grey / light for the rest.
static void lookOf(const SmallImage& im, float x0, float y0, float x1, float y1, uint8_t* out) {
  std::fill(out, out + kLookBins, (uint8_t)0);
  float full = std::max(1.f, (x1 - x0) * (y1 - y0));
  int ax = std::max(0, (int)std::lround(x0)), bx = std::min(im.w, (int)std::lround(x1));
  int ay = std::max(0, (int)std::lround(y0)), by = std::min(im.h, (int)std::lround(y1));
  if (bx <= ax || by <= ay || (float)(bx - ax) * (by - ay) < 0.5f * full) return;  // mostly cut off by the frame
  float h[kLookBins] = {}, sum = 0;
  for (int y = ay; y < by; y++)
    for (int x = ax; x < bx; x++) {
      const uint8_t* p = &im.rgb[((size_t)y * im.w + x) * 3];
      float r = p[0] / 255.f, g = p[1] / 255.f, b = p[2] / 255.f;
      float mx = std::max({r, g, b}), c = mx - std::min({r, g, b});
      // Dark cloth has little chroma even when its colour is plain to see: judge it against its brightness.
      float vivid = std::clamp((c / std::max(mx, 0.15f) - 0.18f) / 0.27f, 0.f, 1.f) * std::clamp((mx - 0.08f) / 0.12f, 0.f, 1.f);
      if (vivid > 0) {
        float hue = mx == r ? (g - b) / c : mx == g ? 2.f + (b - r) / c : 4.f + (r - g) / c;
        hue = (hue < 0 ? hue + 6.f : hue) * 2.f;  // 0..12, shared by the two nearest bins
        int k = (int)hue;
        float t = hue - k;
        h[k % 12] += vivid * (1 - t);
        h[(k + 1) % 12] += vivid * t;
      }
      float grey = 1.f - vivid, lum = std::clamp(0.3f * r + 0.59f * g + 0.11f * b, 0.f, 1.f) * 2.f;
      h[12] += grey * std::max(0.f, 1.f - lum);
      h[13] += grey * (1.f - std::fabs(lum - 1.f));
      h[14] += grey * std::max(0.f, lum - 1.f);
      sum += 1.f;
    }
  for (int k = 0; k < kLookBins; k++) out[k] = (uint8_t)std::lround(255.f * h[k] / sum);
}

void describePeople(const SmallImage& im, const std::vector<Face>& faces, std::vector<Person>& out) {
  out.clear();
  float L = (float)std::max(im.w, im.h);
  std::vector<Face> f;
  for (const Face& a : faces)
    if (a.h >= 0.02f * L && a.h > 0 && a.w > 0) f.push_back(a);
  std::sort(f.begin(), f.end(), [](const Face& a, const Face& b) { return a.h > b.h; });
  for (const Face& a : f) {
    if (a.h < 0.5f * f[0].h) break;  // people far behind are not what this photo is about
    if ((int)out.size() >= kMaxPeople) break;
    Person p;
    float cx = a.x + a.w * 0.5f;
    p.x = cx / L;
    p.y = (a.y + a.h * 0.5f) / L;
    p.size = a.h / L;
    p.sharp = regionSharpness(im, (int)(cx - a.w), (int)a.y, (int)(cx + a.w), (int)(a.y + 3 * a.h));
    // Body parts by the usual proportions; narrow, so arms and background stay out.
    lookOf(im, cx - 0.45f * a.w, a.y - 0.45f * a.h, cx + 0.45f * a.w, a.y + 0.10f * a.h, p.look[0]);
    lookOf(im, cx - 0.70f * a.w, a.y + 1.35f * a.h, cx + 0.70f * a.w, a.y + 3.20f * a.h, p.look[1]);
    lookOf(im, cx - 0.55f * a.w, a.y + 4.10f * a.h, cx + 0.55f * a.w, a.y + 5.40f * a.h, p.look[2]);
    out.push_back(p);
  }
}

// 0 = the same colours, 1 = nothing in common; -1 when either part is outside its picture.
static float lookDistance(const uint8_t* a, const uint8_t* b) {
  int sa = 0, sb = 0;
  float d = 0;
  for (int k = 0; k < kLookBins; k++) {
    sa += a[k];
    sb += b[k];
    d += std::fabs((float)a[k] - b[k]);
  }
  return sa && sb ? d / (sa + sb) : -1.f;
}

bool samePerson(const Person& a, const Person& b, float seconds) {
  float top = lookDistance(a.look[1], b.look[1]), legs = lookDistance(a.look[2], b.look[2]), head = lookDistance(a.look[0], b.look[0]);
  if (top < 0 && legs < 0) return false;  // only a face: not enough to say
  if (top > 0.30f || legs > 0.45f || head > 0.55f) return false;
  // Someone who runs towards the camera grows steadily. A sudden jump is the next runner, even in
  // the same club shirt.
  float grow = b.size / std::max(1e-6f, a.size), most = 1.35f * (1.f + 0.35f * std::clamp(seconds, 0.f, 3.f));
  return grow < most && grow > 0.92f;  // the face box itself wavers by a few percent
}

static float cosine(const PhotoInfo& a, const PhotoInfo& b) {
  float s = 0;
  for (int k = 0; k < kEmbDim; k++) s += a.emb[k] * b.emb[k];
  return s;
}

// The same people in both (a is the earlier photo). One of them may show more: a face far behind is
// found in one photo and missed in the next, and statues and posters pass for faces now and then. But
// everyone in the photo with fewer must be in the other, and whoever is extra must be well behind.
static bool samePeople(const PhotoInfo& a, const PhotoInfo& b, float seconds) {
  if (a.people.size() >= kMaxPeople || b.people.size() >= kMaxPeople) return false;  // a crowd: more than we can tell
  const bool aFewer = a.people.size() <= b.people.size();
  const std::vector<Person>&few = aFewer ? a.people : b.people, &many = aFewer ? b.people : a.people;
  bool used[kMaxPeople] = {};
  for (const Person& p : few) {
    int hit = -1;
    float best = 1e9f;
    for (size_t j = 0; j < many.size(); j++) {
      if (used[j] || !(aFewer ? samePerson(p, many[j], seconds) : samePerson(many[j], p, seconds))) continue;
      float d = std::fabs(p.x - many[j].x) + std::fabs(p.size - many[j].size);
      if (d < best) best = d, hit = (int)j;
    }
    if (hit < 0) return false;
    used[hit] = true;
  }
  for (size_t j = 0; j < many.size(); j++)
    if (!used[j] && many[j].size > 0.75f * many[0].size) return false;
  return true;
}

std::vector<int> groupRunners(const std::vector<PhotoInfo>& photos) {
  const int64_t kGap = 1, kSpan = 12;  // seconds between two photos of a burst; a whole burst
  int n = (int)photos.size();
  std::vector<int> order(n), group(n);
  for (int i = 0; i < n; i++) order[i] = group[i] = i;
  std::sort(order.begin(), order.end(), [&](int a, int b) {
    if (photos[a].shot != photos[b].shot) return photos[a].shot < photos[b].shot;
    return photos[a].path < photos[b].path;
  });
  struct Burst {
    int id, first, last;
    int most;  // the photo with the most people: shows everyone of this burst
  };
  std::vector<Burst> open;  // several at once: two photographers' photos in one folder
  for (int i : order) {
    const PhotoInfo& p = photos[i];
    open.erase(std::remove_if(open.begin(), open.end(),
                              [&](const Burst& b) {
                                return p.shot - photos[b.last].shot > kGap || p.shot - photos[b.first].shot > kSpan;
                              }),
               open.end());
    int hit = -1;
    for (int k = (int)open.size() - 1; k >= 0 && hit < 0; k--) {
      const PhotoInfo &q = photos[open[k].last], &all = photos[open[k].most];
      float dt = (float)(p.shot - q.shot);
      bool timed = p.shot && q.shot, ai = p.hasAi && q.hasAi;
      if (!ai) continue;
      float c = cosine(p, q);
      if (p.persons > 0) {
        // Against the last photo, and the one that shows everyone, so small steps never add up to
        // someone else and nobody is only in a photo that is dropped.
        if (c > (timed ? 0.80f : 0.95f) && q.persons > 0 && samePeople(q, p, timed ? dt : 0.f) &&
            (open[k].most == open[k].last || samePeople(all, p, 3.f)))
          hit = k;
      } else if (timed && dt <= 1 && p.persons == 0 && q.persons == 0 && c > 0.985f) {
        hit = k;  // nobody's face to go by (turned away, or no people): only all but identical photos
      }
    }
    if (hit < 0) {
      open.push_back({i, i, i, i});
    } else {
      group[i] = open[hit].id;
      open[hit].last = i;
      if (p.persons > photos[open[hit].most].persons) open[hit].most = i;
    }
  }
  return group;
}

}  // namespace ai
