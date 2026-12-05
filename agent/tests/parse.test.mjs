import test from "node:test";
import assert from "node:assert/strict";
import {
  accountInfo,
  addToPlaylist,
  album,
  browse,
  isRadioId,
  panelVideo,
  parseLyrics,
  parseSearch,
  parseSuggestions,
  playlist,
  playlistEditResult,
  resolvePlaylistId,
  seconds,
  sizedImage,
  twoRow,
} from "../parse.js";

test("isRadioId and resolvePlaylistId strictly prefer real playlist IDs over RD* radio IDs", () => {
  assert.equal(isRadioId("RDAMPLLM"), true);
  assert.equal(isRadioId("RDAMVMabc123"), true);
  assert.equal(isRadioId("LM"), false);
  assert.equal(isRadioId("PL123456"), false);

  assert.equal(resolvePlaylistId("playlist", "VLLM", { playlistId: "RDAMPLLM" }), "LM");
  assert.equal(
    resolvePlaylistId("playlist", "VLPLabc", { playlistId: "PLabc" }),
    "PLabc",
  );
  assert.equal(resolvePlaylistId("playlist", "VLLM", null), "LM");
});

test("playlist() prioritizes real LM playlistId over RDAMPLLM radio button and stamps tracks", () => {
  const data = {
    contents: {
      twoColumnBrowseResultsRenderer: {
        tabs: [
          {
            tabRenderer: {
              content: {
                sectionListRenderer: {
                  contents: [
                    {
                      musicResponsiveHeaderRenderer: {
                        title: { runs: [{ text: "Liked Music" }] },
                        subtitle: { runs: [{ text: "321 songs" }] },
                        buttons: [
                          {
                            buttonRenderer: {
                              navigationEndpoint: {
                                watchPlaylistEndpoint: { playlistId: "RDAMPLLM" },
                              },
                            },
                          },
                          {
                            buttonRenderer: {
                              navigationEndpoint: {
                                watchPlaylistEndpoint: { playlistId: "LM" },
                              },
                            },
                          },
                        ],
                      },
                    },
                  ],
                },
              },
            },
          },
        ],
        secondaryContents: {
          sectionListRenderer: {
            contents: [
              {
                musicPlaylistShelfRenderer: {
                  playlistId: "LM",
                  contents: [
                    {
                      musicResponsiveListItemRenderer: {
                        playlistItemData: { videoId: "dQw4w9WgXcQ" },
                        flexColumns: [
                          {
                            musicResponsiveListItemFlexColumnRenderer: {
                              text: {
                                runs: [
                                  {
                                    text: "Sample Track",
                                    navigationEndpoint: {
                                      watchEndpoint: {
                                        videoId: "dQw4w9WgXcQ",
                                        playlistId: "RDAMPLLM",
                                      },
                                    },
                                  },
                                ],
                              },
                            },
                          },
                          {
                            musicResponsiveListItemFlexColumnRenderer: {
                              text: { runs: [{ text: "Sample Artist" }] },
                            },
                          },
                        ],
                      },
                    },
                  ],
                },
              },
            ],
          },
        },
      },
    },
  };

  const parsed = playlist(data, "VLLM");
  assert.equal(parsed.title, "Liked Music");
  assert.equal(parsed.playlistId, "LM");
  assert.equal(parsed.radio?.playlistId, "RDAMPLLM");
  assert.equal(parsed.tracks.length, 1);
  assert.equal(parsed.tracks[0].playlistId, "LM");
});

test("twoRow library playlist card strips VL prefix when overlay only exposes RDAMPL radio", () => {
  const card = twoRow({
    title: { runs: [{ text: "Programming" }] },
    subtitle: { runs: [{ text: "Playlist" }, { text: " • " }, { text: "DemoUser" }] },
    navigationEndpoint: {
      browseEndpoint: {
        browseId: "VLPLDemoPlaylist0001",
        browseEndpointContextSupportedConfigs: {
          browseEndpointContextMusicConfig: { pageType: "MUSIC_PAGE_TYPE_PLAYLIST" },
        },
      },
    },
    thumbnailOverlay: {
      musicItemThumbnailOverlayRenderer: {
        content: {
          musicPlayButtonRenderer: {
            playNavigationEndpoint: {
              watchPlaylistEndpoint: { playlistId: "RDAMPLPLDemoPlaylist0001" },
            },
          },
        },
      },
    },
  });

  assert.equal(card.kind, "playlist");
  assert.equal(card.playlistId, "PLDemoPlaylist0001");
});

test("seconds, sizedImage, lyrics, accountInfo, addToPlaylist, and playlistEditResult work cleanly", () => {
  assert.equal(seconds("3:45"), 225);
  assert.equal(seconds("1:02:03"), 3723);
  assert.equal(seconds("bad"), 0);

  assert.equal(
    sizedImage("https://lh3.googleusercontent.com/abc=w60-h60-l90-rj", 544),
    "https://lh3.googleusercontent.com/abc=w544-h544-l90-rj",
  );

  const timed = parseLyrics(
    {
      timedLyricsData: {
        sourceMessage: "Musixmatch",
        timedLyricsData: [
          { lyricLine: "Line 2", cueRange: { startTimeMilliseconds: "5000", endTimeMilliseconds: "8000" } },
          { lyricLine: "Line 1", cueRange: { startTimeMilliseconds: "1000", endTimeMilliseconds: "4000" } },
        ],
      },
    },
    null,
  );
  assert.equal(timed.kind, "timed");
  assert.equal(timed.lines[0].text, "Line 1");
  assert.equal(timed.lines[1].t, 5000);

  const acc = accountInfo({
    activeAccountHeaderRenderer: {
      accountName: { runs: [{ text: "DemoChannel" }] },
      channelHandle: { runs: [{ text: "@demochannel" }] },
      accountPhoto: { thumbnails: [{ url: "https://yt3.ggpht.com/a=s88-c-k", width: 88 }] },
    },
  });
  assert.equal(acc.name, "DemoChannel");
  assert.equal(acc.email, "@demochannel");
  assert.match(acc.avatar, /=s64-/);

  const opts = addToPlaylist({
    contents: [
      { playlistAddToOptionRenderer: { playlistId: "PL1", title: { simpleText: "Focus" }, shortBylineText: { simpleText: "12 songs" } } },
      { playlistAddToOptionRenderer: { playlistId: "PL1", title: { simpleText: "Focus" } } },
    ],
  });
  assert.equal(opts.playlists.length, 1);
  assert.equal(playlistEditResult({ status: "STATUS_SUCCEEDED" }), "added");
  assert.equal(playlistEditResult({ status: "STATUS_FAILED" }), "duplicate");
});

test("panelVideo handles wrapped song/video twins and browse routes by ID prefix", () => {
  const wrapped = panelVideo({
    playlistPanelVideoWrapperRenderer: {
      primaryRenderer: {
        playlistPanelVideoRenderer: {
          videoId: "abc123456",
          title: { runs: [{ text: "Track A" }] },
          lengthText: { runs: [{ text: "4:10" }] },
          shortBylineText: { runs: [{ text: "Artist A" }] },
        },
      },
    },
  });
  assert.equal(wrapped.videoId, "abc123456");
  assert.equal(wrapped.duration, 250);
  assert.equal(browse("MPREb_test", {}).kind, "album");
  assert.equal(browse("UC12345", {}).kind, "artist");
  assert.equal(browse("VLLM", {}).playlistId, "LM");
  assert.deepEqual(parseSuggestions({ contents: [{ searchSuggestionRenderer: { suggestion: { runs: [{ text: "synthwave" }] } } }] }), ["synthwave"]);
  assert.equal(parseSearch({}).all.length, 0);
  assert.equal(album({}).kind, "album");
});
