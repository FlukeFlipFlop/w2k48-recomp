# Motivation
I'm fond of the WipEout franchise, and somewhat facinated about emulation and game preservation.
Being able to play a game on a modern platform is amazing.

I really miss having a WipEout-like racing game on PC/PC-handhelds, and the Vita WipEout 2048 was a good
middleground of what could somewhat easily be enabled to run and be optimized for PC-handhelds.

Looking back, maybe I should have taken a look at the PS4 Omega Collection instead.

I also wanted to see how efficient LLMs are at rebuilding/understanding code, and this was a good investment of time.

# How did this project start?
Well, (static) recomping of games became huge. The PS Vita and WipEout game of that era weren't really getting attention, so why not recomp that.
There's already a working emulator via Vita3K, so a good starting point, and had just recently been made more compatible with the game.

# Why a static recomp and not a decomp?
I think decompilations are more meaningful, because they provide long term information and allow better optimizations, maintenance, portability and modding.
But are also way more effort. For a Vita game, it's already in the middle ground where it's structure is modern and well understood (arm) but also runs on hardware that's weak.

Also, the suggested approach generally is to do byte-to-byte decompilation, but that needs to actual compiler that was used for the game. There is a Sony SDKs floating around the internet, but it didn't seem to match
what the game actually was compiled with when I started with version 1.00. Maybe 1.04 would match? Somebody can try it out.

My thought was that we should get a recomp working first, and see how terribly it runs. If we need to optimize,
one way would be to start decompiling hot spots of the translated game.

## Why not use REA?
ReverseEngineerAnything was a hot topic when I started this project, but I didn't think it would add anything meaningful because the intent wasn't really to just decompile. Decompilation would be a happy side effect of the optimizations of this game.

# AI-assisted coding

In the order I used them:

| Model(s) | Role | How it went |
|---|---|---|
| Gemini Pro, Gemini 4 Flash (Google Antigravity in VS Code) | everything | Went nowhere. Coding-wise both are terrible: they churn too long on problems and most of the time don't validate their own fixes. |
| DeepSeek V4 Pro and Flash, later V4.1 Flash | everything | Decent, at least Flash for its cost. Great for bounded tasks, not so much for deeper thinking, correlating information and having insights. |
| Gemini Argon + DeepSeek V4.1 Flash | Argon defines the tasks, Flash implements them | Worked for a while, but still a pretty manual process. |
| Claude Code: Opus 5.5 + Sonnet 5.5 (the last month) | Opus acts as tech team lead and delegates tasks to Sonnet | Works quite well; the same setup I use at work. |

## Other learnings
1. Coding agents should always try to validate what they wrote. When it's code and it either works or it doesn't,
that's generally easy, unless they assumed some wrong information. Having a smart LLM (Argon, Opus) generally catches that.
The problem is when it's not easy to validate, such the game renderer. I think I spent around a month with Argon+Deepseek trying to debug why the game race rendering was broken. It helps to explain to it what the game kind of looks like (generally grey background, with little colors, muted blue sky/race track), and why the polygons on the screen were wrong.

2. Don't leave the LLM unattended or give it vague goals. It likes to churn in place when it isn't making any progress, wasting time and tokens/money.
This is also the reason why I added the navigation harness. It makes it easy for the agents to navigate 
through the games interface without having to guess how to get to places and end up doing wrong experiments.
You'd think that a billion/trillion parameter sized LLM knows what WipEout is and how it's played. It doesn't.

3. Did I have problems with LLMs refusing work?
No, not really. But perhaps it's because I started early before some guardrails were added, so the code was already "mine". Also because I didn't really tell it "Go do this, make no mistakes.". I told it small reasonable milestones, iterating on results.