package com.swagstream.client.ui

import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.OutlinedTextFieldDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.input.KeyboardType

@Composable
fun DarkField(label: String, value: String, modifier: Modifier = Modifier, numeric: Boolean = false, onChange: (String) -> Unit) =
    OutlinedTextField(
        value = value, onValueChange = onChange, singleLine = true, modifier = modifier,
        label = { Text(label) },
        keyboardOptions = KeyboardOptions(keyboardType = if (numeric) KeyboardType.Number else KeyboardType.Uri),
        colors = OutlinedTextFieldDefaults.colors(
            focusedTextColor = Swag.Text, unfocusedTextColor = Swag.Text,
            focusedBorderColor = Swag.Accent, unfocusedBorderColor = Swag.TextDim,
            focusedLabelColor = Swag.Accent, unfocusedLabelColor = Swag.TextDim,
            cursorColor = Swag.Accent,
            focusedContainerColor = Swag.Black, unfocusedContainerColor = Swag.Black,
        ),
    )
