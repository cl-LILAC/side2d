-- Used by client_resilience.cpp with no display or GPU.
local function spin(n)
    local count = 0
    while count < n do count = count + 1 end
    return count
end

return {
    draw = function() end,
    init = function(s)
        s.jit_enabled = jit.status()
        assert(spin(100000) == 100000) -- warm a helper outside the timer prototype
        side2.system.after(1, function() spin(1/0) end)
        side2.system.after(1, function()
            assert(not jit.status())
            s.ran = true
        end)
    end,
    check = function(s)
        assert(s.ran, "next timer did not run")
        assert(jit.status() == s.jit_enabled, "timer changed JIT mode")
        jit.off()
        side2.system.after(1, function() s.second = true end)
    end,
    check_disabled = function(s)
        assert(s.second and not jit.status(), "disabled JIT was not preserved")
    end,
}
