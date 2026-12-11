package com.swagstream.client.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.focusable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsFocusedAsState
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/**
 * OLED-safe palette: true black backgrounds, mid-grey text (never pure white), one muted accent.
 * Nothing on screen is brighter than ~60 % grey, and the whole UI dims on idle (see IdleDim).
 */
object Swag {
    val Black = Color(0xFF000000)
    val Surface = Color(0xFF0B0D10)
    val SurfaceFocus = Color(0xFF151A21)
    val Text = Color(0xFF9AA4B1)
    val TextDim = Color(0xFF5E6772)
    val Accent = Color(0xFF6F8FB8)
    val Good = Color(0xFF5E9A72)
    val Warn = Color(0xFFB08A4E)
    val Bad = Color(0xFFA45A5A)
}

private val scheme = darkColorScheme(
    primary = Swag.Accent, onPrimary = Swag.Black,
    background = Swag.Black, onBackground = Swag.Text,
    surface = Swag.Surface, onSurface = Swag.Text,
    surfaceVariant = Swag.Surface, onSurfaceVariant = Swag.TextDim,
    secondary = Swag.Accent, onSecondary = Swag.Black,
    outline = Swag.TextDim,
)

@Composable
fun SwagTheme(content: @Composable () -> Unit) = MaterialTheme(colorScheme = scheme, content = content)

@Composable
fun Title(text: String, modifier: Modifier = Modifier) =
    Text(text, color = Swag.Text, fontSize = 22.sp, modifier = modifier)

@Composable
fun Label(text: String, modifier: Modifier = Modifier, color: Color = Swag.Text, size: Int = 15) =
    Text(text, color = color, fontSize = size.sp, modifier = modifier)

/** A dpad/controller-focusable card: dark surface, a thin accent border only while focused. */
@Composable
fun FocusCard(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    content: @Composable BoxScope.() -> Unit,
) {
    val src = remember { MutableInteractionSource() }
    val focused by src.collectIsFocusedAsState()
    val shape = RoundedCornerShape(10.dp)
    Box(
        modifier
            .background(if (focused) Swag.SurfaceFocus else Swag.Surface, shape)
            .border(1.dp, if (focused) Swag.Accent else Color.Transparent, shape)
            .clickable(interactionSource = src, indication = null, onClick = onClick)
            .focusable(interactionSource = src)
            .padding(horizontal = 16.dp, vertical = 12.dp),
        content = content,
    )
}
