-- CRC8 over an 8-byte CAN message (SAE J1850 polynomial 0x1D, init 0x00),
-- written with the bitwise operators and a function of the script's own
--
-- Reads : "B0".."B7"  - the eight data bytes of the message, each 0..255
-- Writes: "CRC"       - the checksum, 0..255, refreshed every tick
--
-- crc8-can-message.lua computes the same checksum from before scripts had
-- bitwise operators: eight 1-bit variables, and the work split over two
-- ticks. With them it is the textbook loop, and the whole message fits in
-- one tick.
--
--
-- HOW IT WORKS
--
-- crc8(crc, b) folds one byte into the checksum: xor the byte in, then eight
-- times over shift the checksum left one place, and when the bit that falls
-- out of the top was a 1, xor in the polynomial. `& 0xFF` keeps it to 8 bits.
--
-- A function is compiled into every place it is called - the device has no
-- call instruction - so the eight calls below are eight copies of crc8 in the
-- script, 243 of its 1024 instructions in all. That is what lets a function
-- cost nothing to call: no jump there and back, no arguments on a stack.
--
-- The bitwise operators work on whole numbers. `crc << 1` is the same as
-- `crc * 2`, and `x >> n` divides by 2^n and rounds down.
--
-- Cost: about 1000 of the 2000 budget units on a CAN Triple, and about 1500
-- on a CAN Triple 2.0, whose units are smaller. Constants written in an
-- expression are loaded each time they are used; that is part of the figure.
--
-- Verified: bytes 01 02 03 04 05 06 07 08 give CRC = 93, as
-- crc8-can-message.lua does.
--
--
-- TO ADAPT IT
--   * Different polynomial: change 0x1D.
--   * Init value 0xFF, and the final xor 0xFF that full J1850 uses: start with
--     `local crc = 0xFF` and publish `crc ~ 0xFF`.
--   * Fewer bytes: drop the calls you do not need.

local function crc8(crc, b)
  crc = crc ~ b
  for i = 1, 8 do
    if crc >= 0x80 then
      crc = ((crc << 1) ~ 0x1D) & 0xFF
    else
      crc = (crc << 1) & 0xFF
    end
  end
  return crc
end

function on_tick()
  local crc = 0
  crc = crc8(crc, sig("B0"))
  crc = crc8(crc, sig("B1"))
  crc = crc8(crc, sig("B2"))
  crc = crc8(crc, sig("B3"))
  crc = crc8(crc, sig("B4"))
  crc = crc8(crc, sig("B5"))
  crc = crc8(crc, sig("B6"))
  crc = crc8(crc, sig("B7"))
  setSig("CRC", crc)
end
