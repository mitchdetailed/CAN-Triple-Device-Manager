-- ---------------------------------------------------------------------------
-- Keypad reply -- read every frame of a request, and answer each one
--
-- A CAN Triple 2.0 script: it needs firmware 2.0.12 or later, because it uses
-- FRAME BUFFERS.  Every frame of "Keypad Status" is held for the script the
-- moment it arrives, so a burst of key presses is answered press by press,
-- however fast they come, even though the script itself runs at 100 Hz.  And
-- "Keypad Reply" goes out only when the script sends it, one frame per press.
--
--   Reads:   message "Keypad Status"  (a receive message in Communications)
--              byte 0          the command: 0x40 is "a key went down"
--              byte 1          the key's number
--              byte 2, bits 0-6  the keypad's node
--   Sends:   message "Keypad Reply"   (a transmit message; set its
--                                       Transmission to Device Script)
--              byte 0          0x43, "acknowledged"
--              byte 1          the key's number
--              byte 2          the node
--   Writes:  "Last Key"        the last key acknowledged
--            "Keypad Dropped"  presses lost because the buffer was full
--
-- TUNING -- the 8 in buffer() is how many frames are held between ticks.  At
-- 100 ticks a second, 8 covers a keypad sending up to 800 frames a second;
-- raise it (up to 32) for a chattier sender, and watch "Keypad Dropped".
--
-- Fields are numbered as Communications numbers them: bits(keypad, 16, 7) is
-- seven bits whose least significant is bit 16, the bottom of byte 2.  A
-- channel the reply message carries can be set with setSig() before send()
-- instead; where the two overlap, the channel wins.
-- ---------------------------------------------------------------------------

local keypad = buffer("Keypad Status", 8)
local reply  = message("Keypad Reply")

function on_tick()
    -- Every press since the last tick, oldest first.
    while count(keypad) > 0 do
        local cmd  = byte(keypad, 0)
        local key  = byte(keypad, 1)
        local node = bits(keypad, 16, 7)

        if cmd == 0x40 then
            setByte(reply, 0, 0x43)
            setByte(reply, 1, key)
            setByte(reply, 2, node)
            send(reply)
            setSig("Last Key", key)
        end

        pop(keypad)          -- the next frame becomes the oldest
    end

    setSig("Keypad Dropped", lost(keypad))
end
