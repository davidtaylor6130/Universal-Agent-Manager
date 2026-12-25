import XCTest
@testable import UAM

final class TranscriptTests: XCTestCase
{
    func testDayDividersMarkTheFirstMessageOfEachDay()
    {
        let today = Date.now.ISO8601Format()
        let earlier = Date.now.addingTimeInterval(-3 * 86400).ISO8601Format()
        let messages = [(0, earlier), (1, earlier), (2, today), (3, ""), (4, today)].map
        { MobileMessage(index: $0.0, raw: ["role": "user", "content": "m", "createdAt": $0.1]) }
        let dividers = ConversationView.dayDividers(messages)
        XCTAssertEqual(Set(dividers.keys), [0, 2], "Undated messages and later messages on the same day add no divider.")
        XCTAssertEqual(dividers[2], "Today")
    }

    func testToolRunsKeepMixedSubagentOrder()
    {
        let tools: [WireObject] = [["id": "a", "isSubAgent": true], ["id": "x"], ["id": "b", "isSubAgent": true], ["id": "c", "isSubAgent": true], ["id": "y"]]
        let runs = ConversationView.toolRuns(tools).map { $0.map { $0["id"] as? String ?? "" } }
        XCTAssertEqual(runs, [["a"], ["x"], ["b", "c"], ["y"]], "Only adjacent subagents share a row, so the step keeps its real order.")
    }

    func testTextToolsAndFinalAnswerRetainOrderWithoutDuplicatingContent()
    {
        let message = MobileMessage(index: 7, raw: ["role": "assistant", "content": "BeforeAfter", "toolCalls": [["id": "one"], ["id": "two"]],
            "blocks": [["type": "assistant_text", "text": "Before"], ["type": "tool_call", "toolCallId": "one"], ["type": "tool_call", "toolCallId": "two"], ["type": "assistant_text", "text": "After"]]])
        let segments = TranscriptSegments.build(message)
        XCTAssertEqual(segments.map(\.kind), [.text, .tools, .text])
        XCTAssertEqual(segments.map(\.text), ["Before", "", "After"])
        XCTAssertEqual(segments[1].toolIDs, ["one", "two"])
    }

    func testHtmlViewShowsADesktopPlaceholderInItsPosition()
    {
        let message = MobileMessage(index: 3, raw: ["role": "assistant", "content": "Done",
            "blocks": [["type": "html_view", "text": "<p>chart</p>", "title": "Sales chart", "requestId": "html-view:one"], ["type": "assistant_text", "text": "Done"]]])
        let segments = TranscriptSegments.build(message)
        XCTAssertEqual(segments.map(\.kind), [.htmlView, .text])
        XCTAssertEqual(segments.first?.text, "Sales chart")
    }

    func testLegacyContentAndUnreferencedToolsRemainVisible()
    {
        let message = MobileMessage(index: 0, raw: ["role": "assistant", "content": "Kept", "toolCalls": [["id": "orphan"]]])
        let segments = TranscriptSegments.build(message)
        XCTAssertEqual(segments.map(\.kind), [.text, .tools])
        XCTAssertEqual(segments.first?.text, "Kept")
        XCTAssertEqual(segments.last?.toolIDs, ["orphan"])
    }
}
