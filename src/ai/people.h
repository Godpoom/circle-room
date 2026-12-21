// Telling runners apart in bursts. A person is described by the colours they wear (head, top,
// legs), found from the place of the face. Nothing here recognises a face: the description only
// says whether two photos taken seconds apart can show the same people.
#pragma once
#include <cstdint>
#include <vector>

namespace ai {

struct SmallImage;
struct Face;
struct PhotoInfo;

constexpr int kMaxPeople = 4;   // the largest ones are kept
constexpr int kLookBins = 15;   // 12 hues + dark, grey, light
constexpr int kLookParts = 3;   // head, top, legs
struct Person {
  float x = 0, y = 0, size = 0;  // face centre and height, share of the long edge
  float sharp = 0;               // of the face and chest, same scale as Features::sharp
  uint8_t look[kLookParts][kLookBins] = {};  // share of each colour, 0..255; all 0 = outside the picture
};

// People big enough to be a subject; total counts all of them, out holds the largest.
void describePeople(const SmallImage& img, const std::vector<Face>& faces, std::vector<Person>& out, int& total);
bool samePerson(const Person& a, const Person& b, float seconds);

// Bursts of the same people: a group id per photo. When in doubt photos stay apart, because one
// photo too many costs a glance and a runner without a photo is lost.
std::vector<int> groupRunners(const std::vector<PhotoInfo>& photos);

}  // namespace ai
