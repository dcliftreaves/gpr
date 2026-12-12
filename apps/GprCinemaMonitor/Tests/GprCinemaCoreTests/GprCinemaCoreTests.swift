// SPDX-License-Identifier: Apache-2.0 OR MIT
import XCTest
@testable import GprCinemaCore

final class GprCinemaCoreTests: XCTestCase {
    func testShutterAngleAndEndpointNormalization() {
        XCTAssertEqual(CinemaMath.shutterMicroseconds(angleDegrees: 180.0, fps: 24), 20833)
        XCTAssertEqual(CinemaMath.shutterMicroseconds(angleDegrees: 172.8, fps: 24), 20000)
        XCTAssertEqual(CinemaMath.shutterMicroseconds(angleDegrees: 144.0, fps: 24), 16667)
        XCTAssertEqual(CinemaMath.shutterMicroseconds(angleDegrees: 0.0, fps: 24), 0)

        XCTAssertEqual(CinemaMath.normalizedBaseURL(from: "192.168.16.67")?.absoluteString, "http://192.168.16.67:8080")
        XCTAssertEqual(CinemaMath.normalizedBaseURL(from: "gpr-pi.local:8080")?.absoluteString, "http://gpr-pi.local:8080")
    }

    func testDecodeLiveStatusWithWaveformAndFiveZones() throws {
        let json = """
        {"recording":false,"codec":"AN02","current_clip":"","width":2028,"height":1520,"sample_bits":12,"fps":24,
         "recorded_frames":0,"overruns":0,"exposure_us":20833,"analogue_gain":2.0,"colour_temperature_k":5600,
         "focus_score":42.5,"focus_zones":[39.1,41.2,45.0,38.8,40.4],"focus_balance":0.942,
         "focus_zoom":false,"peaking":true,"false_color":true,"zebras":false,"awb_locked":false,"ettr":true,
         "cinepi_redis":true,"calibrated_profile":"Sony IMX477 + Official 16mm f/1.4 C-Mount",
         "disk_free_bytes":606087380992,"est_minutes_remaining":662.01,
         "wf_min":[10,12],"wf_avg":[90,95],"wf_max":[210,220]}
        """
        let status = try JSONDecoder().decode(CameraStatus.self, from: Data(json.utf8))
        XCTAssertEqual(status.codec, "AN02")
        XCTAssertEqual(status.isoEstimate, 200)
        XCTAssertEqual(status.shutterFractionLabel, "1/48s")
        XCTAssertEqual(status.focusZones?.count, 5)
        XCTAssertEqual(status.falseColor, true)
        XCTAssertEqual(status.cinepiRedis, true)
    }

    func testMjpegAccumulatorExtractsSplitFrames() {
        let acc = MjpegFrameAccumulator()
        let f1 = Data([0xFF, 0xD8, 0x11, 0x22, 0x33, 0xFF, 0xD9])
        let f2 = Data([0xFF, 0xD8, 0x44, 0x55, 0xFF, 0xD9])
        let boundary = Data("--gprframe\r\nContent-Type: image/jpeg\r\n\r\n".utf8)
        var stream = Data()
        stream.append(boundary)
        stream.append(f1)
        stream.append(boundary)
        stream.append(f2)

        let partA = stream.prefix(stream.count - 4)
        let partB = stream.suffix(4)
        let outA = acc.append(Data(partA))
        let outB = acc.append(Data(partB))
        XCTAssertEqual(outA, [f1])
        XCTAssertEqual(outB, [f2])
    }

    func testParseCube3DLutAndBuiltInFilmPacks() throws {
        XCTAssertEqual(FilmLookEngine.builtInPacks.count, 6)
        XCTAssertNil(FilmLookEngine.builtInPacks[0].cubeData)
        XCTAssertEqual(FilmLookEngine.builtInPacks[1].badge, "2383")
        XCTAssertEqual(FilmLookEngine.builtInPacks[1].cubeData?.count, 17 * 17 * 17 * 4 * 4)

        let cubeText = """
        # Test 2x2x2 identity .cube LUT
        TITLE "Kodak Test"
        LUT_3D_SIZE 2
        0.0 0.0 0.0
        1.0 0.0 0.0
        0.0 1.0 0.0
        1.0 1.0 0.0
        0.0 0.0 1.0
        1.0 0.0 1.0
        0.0 1.0 1.0
        1.0 1.0 1.0
        """
        let look = try CubeLutParser.parse(cubeText)
        XCTAssertEqual(look.name, "Kodak Test")
        XCTAssertEqual(look.dimension, 2)
        XCTAssertEqual(look.cubeData?.count, 2 * 2 * 2 * 4 * 4)
    }
}
