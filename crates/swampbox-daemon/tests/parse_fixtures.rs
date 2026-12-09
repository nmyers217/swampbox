use serde_json::{Value, json};
use swampbox_core::model::TrackRef;
use swampbox_daemon::parse;

fn fixture(name: &str) -> Value {
    let raw = match name {
        "search" => include_str!("fixtures/search.json"),
        "album" => include_str!("fixtures/album.json"),
        "playlist" => include_str!("fixtures/playlist.json"),
        "artist" => include_str!("fixtures/artist.json"),
        "watch" => include_str!("fixtures/watch.json"),
        "lyrics_timed" => include_str!("fixtures/lyrics_timed.json"),
        "lyrics_plain" => include_str!("fixtures/lyrics_plain.json"),
        other => panic!("unknown fixture: {other}"),
    };
    serde_json::from_str(raw).expect("valid fixture json")
}

#[test]
fn golden_parse_search() {
    let parsed = parse::parse_search(&fixture("search"), false);

    assert_eq!(parsed["top"]["kind"], "artist");
    assert_eq!(parsed["top"]["title"], "Boards of Canada");
    assert_eq!(parsed["top"]["browseId"], "UC_boc_123");
    assert_eq!(parsed["continuation"], "CONT_SEARCH_PAGE_2");

    let songs = parsed["songs"].as_array().unwrap();
    assert_eq!(songs.len(), 2);
    // Top card song inherits artist from top artist card
    assert_eq!(songs[0]["videoId"], "yT0gRc2c2wQ");
    assert_eq!(songs[0]["title"], "Roygbiv");
    assert_eq!(songs[0]["artists"][0]["name"], "Boards of Canada");
    assert_eq!(songs[0]["artists"][0]["id"], "UC_boc_123");
    assert_eq!(songs[0]["duration"], 151);

    assert_eq!(songs[1]["videoId"], "A2zKARkpDW4");
    assert_eq!(songs[1]["title"], "Dayvan Cowboy");
    assert_eq!(songs[1]["album"]["name"], "The Campfire Headphase");
    assert_eq!(songs[1]["album"]["id"], "MPREb_campfire");
    assert_eq!(songs[1]["duration"], 300);

    let albums = parsed["albums"].as_array().unwrap();
    assert_eq!(albums.len(), 1);
    assert_eq!(albums[0]["browseId"], "MPREb_mhtrtc");
    assert_eq!(albums[0]["title"], "Music Has the Right to Children");
    assert_eq!(parsed["all"].as_array().unwrap().len(), 3);
}

#[test]
fn golden_parse_album() {
    let parsed = parse::parse_browse("MPREb_geogaddi", &fixture("album"));

    assert_eq!(parsed["kind"], "album");
    assert_eq!(parsed["title"], "Geogaddi");
    assert_eq!(parsed["subtitle"], "Album · 2002");
    assert_eq!(parsed["playlistId"], "OLAK5uy_geogaddi");
    assert_eq!(
        parsed["artists"],
        json!([{ "name": "Boards of Canada", "id": "UC_boc_123" }])
    );
    assert_eq!(
        parsed["thumb"],
        "https://lh3.googleusercontent.com/geogaddi=w544-h544-l90-rj"
    );

    let tracks = parsed["tracks"].as_array().unwrap();
    assert_eq!(tracks.len(), 1);
    assert_eq!(tracks[0]["videoId"], "F7bKe_Zgk4o");
    assert_eq!(tracks[0]["title"], "Music Is Math");
    assert_eq!(tracks[0]["duration"], 321);
    // Inherited from album header
    assert_eq!(
        tracks[0]["artists"],
        json!([{ "name": "Boards of Canada", "id": "UC_boc_123" }])
    );
    assert_eq!(tracks[0]["album"], json!({ "name": "Geogaddi", "id": "" }));
    assert_eq!(
        tracks[0]["thumb"],
        "https://lh3.googleusercontent.com/geogaddi=w120-h120-l90-rj"
    );
}

#[test]
fn golden_parse_playlist() {
    let parsed = parse::parse_browse("VLPL_late_night", &fixture("playlist"));

    assert_eq!(parsed["kind"], "playlist");
    assert_eq!(parsed["title"], "Late Night Coding");
    assert_eq!(parsed["subtitle"], "2 songs · 8 minutes");
    assert_eq!(parsed["author"], "ogremagi");
    assert_eq!(parsed["playlistId"], "PL_late_night");
    assert_eq!(parsed["continuation"], "CONT_PL_2");

    let tracks = parsed["tracks"].as_array().unwrap();
    assert_eq!(tracks.len(), 1);
    assert_eq!(tracks[0]["videoId"], "UBS4Gi1y_nc");
    assert_eq!(tracks[0]["title"], "Windowlicker");
    assert_eq!(tracks[0]["duration"], 367);
    // Radio playlistId on track is replaced by the real playlistId
    assert_eq!(tracks[0]["playlistId"], "PL_late_night");
}

#[test]
fn golden_parse_artist() {
    let parsed = parse::parse_browse("UC_aphex", &fixture("artist"));

    assert_eq!(parsed["kind"], "artist");
    assert_eq!(parsed["title"], "Aphex Twin");
    assert_eq!(parsed["subtitle"], "3.4M monthly audience");
    assert_eq!(
        parsed["shuffle"],
        json!({ "videoId": "UBS4Gi1y_nc", "playlistId": "RDEM_aphex_shuffle", "params": "wAEB8gECGAE=" })
    );
    assert_eq!(
        parsed["radio"],
        json!({ "videoId": "", "playlistId": "RDAMPL_aphex_radio", "params": "" })
    );

    let sections = parsed["sections"].as_array().unwrap();
    assert_eq!(sections.len(), 1);
    assert_eq!(sections[0]["title"], "Top songs");
    assert_eq!(sections[0]["items"][0]["videoId"], "MBFXJw7n-fU");
    assert_eq!(sections[0]["items"][0]["title"], "Avril 14th");
}

#[test]
fn golden_parse_watch_info() {
    let watch = parse::parse_watch_info(&fixture("watch"));

    assert_eq!(watch.lyrics_id, "MPLYt_roygbiv_lyrics");
    assert_eq!(watch.like_status, "LIKE");
    assert_eq!(watch.continuation, "CONT_WATCH_2");
    assert_eq!(watch.queue.len(), 2);

    let first = &watch.queue[0];
    assert_eq!(first.video_id, "yT0gRc2c2wQ");
    assert_eq!(first.title, "Roygbiv");
    assert_eq!(
        first.artists,
        vec![TrackRef {
            name: "Boards of Canada".to_string(),
            id: "UC_boc_123".to_string(),
        }]
    );
    assert_eq!(
        first.album,
        Some(TrackRef {
            name: "Music Has the Right to Children".to_string(),
            id: "MPREb_mhtrtc".to_string(),
        })
    );
    assert!((first.duration - 151.0).abs() < f64::EPSILON);
    assert_eq!(first.like_status.as_deref(), Some("LIKE"));

    // Wrapper renderer unwraps cleanly
    let second = &watch.queue[1];
    assert_eq!(second.video_id, "A2zKARkpDW4");
    assert_eq!(second.title, "Dayvan Cowboy");
    assert_eq!(second.artist_names(), vec!["Boards of Canada"]);
    assert!((second.duration - 300.0).abs() < f64::EPSILON);
}

#[test]
fn golden_parse_lyrics() {
    let timed = parse::parse_lyrics(Some(&fixture("lyrics_timed")), None);
    assert_eq!(
        timed,
        json!({
            "kind": "timed",
            "lines": [
                { "t": 1000, "end": 5000, "text": "First line" },
                { "t": 5200, "end": 9100, "text": "Second line" }
            ],
            "text": "",
            "source": "Source: Musixmatch"
        })
    );

    let plain = parse::parse_lyrics(None, Some(&fixture("lyrics_plain")));
    assert_eq!(
        plain,
        json!({
            "kind": "plain",
            "lines": [],
            "text": "Line one\nLine two",
            "source": "Source: LyricFind"
        })
    );

    let none = parse::parse_lyrics(None, None);
    assert_eq!(
        none,
        json!({ "kind": "none", "lines": [], "text": "", "source": "" })
    );
}
