// Private hardware reset seam, compiled only inside the original spu2sys TU.
// Clears prior-device deferred latches; this never delivers an interrupt.
void componentResetTransientState()
{
    has_to_call_irq_dma[0] = false;
    has_to_call_irq_dma[1] = false;
    psxmode = false;
}
