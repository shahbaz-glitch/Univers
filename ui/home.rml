<rml>
<head>
    <title>Obsidian Wing Chat</title>
    <style>
body {
    width: 100%;
    height: 100%;
    margin: 0px;
    padding: 0px;
    overflow: hidden;
    font-family: "Roboto Flex";
}

/* CHAT AREA */

#chat-area {
    position: absolute;
    left: 6%;
    right: 6%;
    bottom: 25.74vw;
    height: 75%;
    display: block;
    overflow-y: auto;
    padding: 1.96vw 0px;
}

/* USER CHAT BUBBLE */

.chat-message {
    display: block;
    width: auto;
    max-width: 88%;
    margin-left: auto;
    margin-bottom: 2.45vw;
    padding: 2.94vw 3.92vw;

    background-color: #020405;
    border: 1dp #48a7c2;
    border-radius: 7.60vw 2.94vw 7.60vw 2.94vw;

    color: #dffaff;
    font-size: 3.92vw;
    line-height: 1.45;
    white-space: pre-wrap;
}

/* AI RESPONSE (ChatGPT-style clean full-width text, no bubble) */

.ai-message {
    display: block;
    width: 100%;
    box-sizing: border-box;
    margin-left: 0px;
    margin-right: 0px;
    margin-bottom: 3.4vw;
    padding: 0.6vw 0px;
    border: 0px;
    background-color: transparent;

    color: #e2f3f8;
    font-size: 3.92vw;
    line-height: 1.55;
    white-space: pre-wrap;
    word-break: break-word;
}

/* INPUT BAR */

#input-bar {
    position: absolute;
    display: block;

    left: 6%;
    bottom: 7.35vw;

    width: 14.22vw;
    height: 14.22vw;

    background-color: #020405;
    border: 1dp #48a7c2;
    border-radius: 7.60vw 2.94vw 7.60vw 2.94vw;

    overflow: hidden;

    transition:
        width 0.8s cubic-out,
        border-radius 0.7s linear-in-out;
}

#input-bar.expanded {
    width: 88%;
}

/* WING HIT AREA */

#wing-hit {
    position: absolute;
    left: 0px;
    bottom: 0px;

    width: 14.22vw;
    height: 14.22vw;

    z-index: 2;
}

/* WING DESIGN */

#wing-button {
    position: absolute;
    left: 1.23vw;
    bottom: 1.72vw;

    width: 11.76vw;
    height: 10.29vw;

    pointer-events: none;

    transition: left 0.8s cubic-out;
}

#input-bar.expanded #wing-button {
    left: 4.2%;
}

/* INPUT SCROLL VIEWPORT (Handles 4-line max height + vertical scroll) */

#input-scroll {
    position: absolute;

    left: 18.63vw;
    right: 12.99vw;
    top: 50%;

    width: auto;
    height: 7.35vw;

    margin-top: -3.68vw;

    overflow-x: hidden;
    overflow-y: hidden;
}

#input-bar.multiline #input-scroll {
    left: 4.17vw;
    right: 2.45vw;
    top: 2.24vw;

    width: auto;
    margin-top: 0px;

    overflow-x: hidden;
    overflow-y: auto;
}

#input-scroll scrollbarvertical {
    width: 0px;
}

#input-scroll scrollbarhorizontal {
    height: 0px;
}

/* MESSAGE INPUT (Never vertically overflows internally) */

#message-input {
    position: relative;
    display: block;

    width: 100%;
    height: 100%;

    padding: 0.74vw 0px 0.49vw 0px;

    font-size: 4.17vw;
    line-height: 5.88vw;

    color: #dffaff;
    background-color: transparent;

    border-width: 0px;
    border-color: transparent;

    overflow: hidden;

    caret-color: #65dfff;

    opacity: 0;

    transition: opacity 0.15s linear-in-out;
}

#input-bar.expanded #message-input {
    opacity: 1;
}

#input-bar.multiline #message-input {
    padding: 0px;
    overflow: hidden;
}

/* SEND BUTTON */

#send-button {
    position: absolute;

    display: none;

    right: 2.45vw;
    bottom: 3.55vw;

    width: 7.11vw;
    height: 7.11vw;

    opacity: 0;
}

#input-bar.expanded #send-button {
    display: block;
    opacity: 1;
}

/* PULSE AND ARROW WRAPPERS */

#send-button .pulse-icon,
#send-button .arrow-icon {
    position: absolute;

    left: 0px;
    top: 0px;

    width: 100%;
    height: 100%;

    transition: opacity 0.15s linear-in-out;
}

#send-button .pulse-icon svg,
#send-button .arrow-icon svg {
    width: 100%;
    height: 100%;
    display: block;
}

.pulse-icon {
    opacity: 1;
}

.arrow-icon {
    opacity: 0;
}

#input-bar.has-text .pulse-icon {
    opacity: 0;
}

#input-bar.has-text .arrow-icon {
    opacity: 1;
}

/* TEXT SELECTION OVERLAY (Input Bar + AI Responses) */

#sel-highlight-layer {
    position: absolute;
    left: 0px;
    top: 0px;
    width: 100%;
    height: 100%;
    pointer-events: none;
    overflow: hidden;
    z-index: 40;
}

.sel-highlight-rect {
    position: absolute;
    background-color: #3cc8ec40;
    border-radius: 3dp;
    pointer-events: none;
}

.sel-handle {
    position: absolute;
    width: 22dp;
    height: 26dp;
    box-sizing: border-box;
    display: flex;
    align-items: center;
    justify-content: center;
    z-index: 50;
}

.sel-handle.hidden {
    visibility: hidden;
    left: -2000dp;
    top: -2000dp;
}

.sel-handle-svg {
    display: block;
    width: 22dp;
    height: 26dp;
}

#sel-toolbar {
    position: absolute;
    display: flex;
    flex-direction: row;
    align-items: center;
    height: 36dp;
    padding: 0dp 4dp;
    box-sizing: border-box;
    border-radius: 18dp;
    border: 1dp #3a7b91;
    background-color: #020405f2;
    box-shadow:
        #000000aa 0px 4dp 12dp;
    z-index: 60;
}

#sel-toolbar.hidden {
    visibility: hidden;
    left: -2000dp;
    top: -2000dp;
}

.sel-btn {
    display: flex;
    align-items: center;
    justify-content: center;
    width: 34dp;
    height: 30dp;
    padding: 0dp;
    box-sizing: border-box;
}

.sel-btn.hidden {
    display: none;
}

.sel-btn.sep {
    border-left: 1dp #2a5d7070;
}

.sel-icon {
    display: block;
    width: 15dp;
    height: 15dp;
}

/* LANDSCAPE RESPONSIVE SCALING */

@media (orientation: landscape) {

    #chat-area {
        bottom: 25.74vh;
        padding: 1.96vh 0px;
    }

    .chat-message {
        margin-bottom: 2.45vh;
        padding: 2.94vh 3.92vh;

        border: 1dp #48a7c2;
        border-radius: 7.60vh 2.94vh 7.60vh 2.94vh;

        font-size: 3.92vh;
    }

    .ai-message {
        margin-bottom: 3.4vh;
        padding: 0.6vh 0px;
        font-size: 3.92vh;
    }

    #input-bar {
        bottom: 7.35vh;

        width: 14.22vh;
        height: 14.22vh;

        border: 1dp #48a7c2;
        border-radius: 7.60vh 2.94vh 7.60vh 2.94vh;
    }

    #wing-hit {
        width: 14.22vh;
        height: 14.22vh;
    }

    #wing-button {
        left: 1.23vh;
        bottom: 1.72vh;

        width: 11.76vh;
        height: 10.29vh;
    }

    #input-scroll {
        left: 18.63vh;
        right: 12.99vh;

        height: 7.35vh;
        margin-top: -3.68vh;
    }

    #input-bar.multiline #input-scroll {
        left: 4.17vh;
        right: 2.45vh;
        top: 2.24vh;

        margin-top: 0px;
    }

    #message-input {
        padding: 0.74vh 0px 0.49vh 0px;

        font-size: 4.17vh;
        line-height: 5.88vh;
    }

    #input-bar.multiline #message-input {
        padding: 0px;
    }

    #send-button {
        right: 2.45vh;
        bottom: 3.55vh;

        width: 7.11vh;
        height: 7.11vh;
    }

}
    </style>
</head>
<body>

<div id="chat-area"></div>

<div id="input-bar">

    <div id="wing-hit"></div>

    <svg id="wing-button"
         viewBox="0 0 54 44"
         xmlns="http://www.w3.org/2000/svg">

        <path
            d="M3 22L14 5H39L51 15L42 39H15L3 22Z"
            fill="#07131E"
            stroke="#5EDFF1"
            stroke-width="1.2"
            stroke-linejoin="round"/>

        <path
            d="M10 22L18 10H36L44 16L37 34H18L10 22Z"
            fill="none"
            stroke="#6ADCF0"
            stroke-opacity=".55"
            stroke-width=".8"/>

        <path
            d="M18 30L31 11L35 15L23 33Z"
            fill="#8BF1FF"
            fill-opacity=".16"
            stroke="#A4F6FF"
            stroke-width="1.1"/>

        <path
            d="M23 29L32 15"
            fill="none"
            stroke="#C0FCFF"
            stroke-width="2"
            stroke-linecap="round"/>

        <path
            d="M7 22H14M40 22H47"
            fill="none"
            stroke="#78E8F8"
            stroke-width="1"
            stroke-linecap="round"/>

    </svg>

    <!-- SCROLL VIEWPORT AROUND TEXTAREA -->
    <div id="input-scroll">
        <textarea id="message-input" rows="1"></textarea>
    </div>

    <div id="send-button">

        <div class="pulse-icon">
            <svg viewBox="0 0 38 38" xmlns="http://www.w3.org/2000/svg">
                <path
                    d="M9 12L13 9V31L9 28Z"
                    fill="#16495C"
                    stroke="#65DFF2"
                    stroke-width=".8"
                    stroke-linejoin="round"/>
                <path
                    d="M18 6L22 4V36L18 34Z"
                    fill="#247B96"
                    stroke="#9CEFFF"
                    stroke-width=".9"
                    stroke-linejoin="round"/>
                <path
                    d="M27 12L31 9V31L27 28Z"
                    fill="#16495C"
                    stroke="#65DFF2"
                    stroke-width=".8"
                    stroke-linejoin="round"/>
                <path
                    d="M13 10L13 30M22 5V35M31 10V30"
                    stroke="#D0FAFF"
                    stroke-opacity=".4"
                    stroke-width=".7"/>
            </svg>
        </div>

        <div class="arrow-icon">
            <svg viewBox="0 0 38 38" xmlns="http://www.w3.org/2000/svg">
                <path
                    d="M6 19.5L33 6L24.5 34L18.5 23L6 19.5Z"
                    fill="#16495C"
                    stroke="#83EDFF"
                    stroke-width="1.5"
                    stroke-linejoin="round"/>
                <path
                    d="M18.5 23L33 6"
                    stroke="#D0FAFF"
                    stroke-width="1.3"
                    stroke-linecap="round"/>
            </svg>
        </div>

    </div>

</div>

<!-- TEXT SELECTION LAYER (Highlights, Draggable Handles, Symbol-Only Toolbar) -->
<div id="sel-highlight-layer"></div>

<div id="sel-handle-start" class="sel-handle hidden">
    <svg class="sel-handle-svg" viewBox="0 0 22 26" xmlns="http://www.w3.org/2000/svg">
        <line x1="11" y1="0" x2="11" y2="11" stroke="#7ce6ff" stroke-width="2" stroke-linecap="round"/>
        <circle cx="11" cy="17" r="6.5" fill="#5fd8f2" stroke="#d8faff" stroke-width="1.4"/>
    </svg>
</div>

<div id="sel-handle-end" class="sel-handle hidden">
    <svg class="sel-handle-svg" viewBox="0 0 22 26" xmlns="http://www.w3.org/2000/svg">
        <line x1="11" y1="0" x2="11" y2="11" stroke="#7ce6ff" stroke-width="2" stroke-linecap="round"/>
        <circle cx="11" cy="17" r="6.5" fill="#5fd8f2" stroke="#d8faff" stroke-width="1.4"/>
    </svg>
</div>

<div id="sel-toolbar" class="hidden">
    <div id="sel-btn-cut" class="sel-btn">
        <svg class="sel-icon" width="24" height="24" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg">
            <circle cx="6.5" cy="7" r="2.5" fill="none" stroke="#a6e6f5" stroke-width="1.9"/>
            <circle cx="6.5" cy="17" r="2.5" fill="none" stroke="#a6e6f5" stroke-width="1.9"/>
            <path d="M8.4 8.6 L19 17.5 M8.4 15.4 L19 6.5" fill="none" stroke="#a6e6f5" stroke-width="1.9" stroke-linecap="round"/>
        </svg>
    </div>
    <div id="sel-btn-copy" class="sel-btn">
        <svg class="sel-icon" width="24" height="24" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg">
            <rect x="9" y="9" width="10.5" height="11" rx="2.2" fill="none" stroke="#a6e6f5" stroke-width="1.9"/>
            <path d="M6.5 15 H5.8 C4.8 15 4 14.2 4 13.2 V5.8 C4 4.8 4.8 4 5.8 4 H13.2 C14.2 4 15 4.8 15 5.8 V6.5" fill="none" stroke="#a6e6f5" stroke-width="1.9" stroke-linecap="round"/>
        </svg>
    </div>
    <div id="sel-btn-paste" class="sel-btn">
        <svg class="sel-icon" width="24" height="24" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg">
            <path d="M9 5.5 H6.8 C5.8 5.5 5 6.3 5 7.3 V18.7 C5 19.7 5.8 20.5 6.8 20.5 H17.2 C18.2 20.5 19 19.7 19 18.7 V7.3 C19 6.3 18.2 5.5 17.2 5.5 H15" fill="none" stroke="#a6e6f5" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"/>
            <rect x="9" y="3.5" width="6" height="3.6" rx="1.2" fill="none" stroke="#a6e6f5" stroke-width="1.9"/>
            <path d="M9 12.2 H15 M9 15.8 H13.5" fill="none" stroke="#a6e6f5" stroke-width="1.6" stroke-linecap="round"/>
        </svg>
    </div>
    <div id="sel-btn-select-all" class="sel-btn">
        <svg class="sel-icon" width="24" height="24" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg">
            <path d="M4.5 8.5 V6.2 C4.5 5.2 5.2 4.5 6.2 4.5 H8.5" fill="none" stroke="#a6e6f5" stroke-width="1.9" stroke-linecap="round"/>
            <path d="M15.5 4.5 H17.8 C18.8 4.5 19.5 5.2 19.5 6.2 V8.5" fill="none" stroke="#a6e6f5" stroke-width="1.9" stroke-linecap="round"/>
            <path d="M19.5 15.5 V17.8 C19.5 18.8 18.8 19.5 17.8 19.5 H15.5" fill="none" stroke="#a6e6f5" stroke-width="1.9" stroke-linecap="round"/>
            <path d="M8.5 19.5 H6.2 C5.2 19.5 4.5 18.8 4.5 17.8 V15.5" fill="none" stroke="#a6e6f5" stroke-width="1.9" stroke-linecap="round"/>
            <path d="M8.5 9.5 H15.5 M8.5 12.5 H15.5 M8.5 15.5 H12.8" fill="none" stroke="#a6e6f5" stroke-width="1.7" stroke-linecap="round"/>
        </svg>
    </div>
</div>

</body>
</rml>
