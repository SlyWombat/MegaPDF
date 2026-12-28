package com.megapdf.android

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.rememberModalBottomSheetState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.launch

/**
 * Export as Markdown on a document with scanned pages (#683): whether to read them first. A sheet
 * with a switch, the Material shape for an option on an action about to run; on by default (Dave,
 * 2026-10-21). Swiping it away answers null, and nothing is exported.
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun ReadScansSheet(pageCount: Int, onAnswer: (Boolean?) -> Unit) {
    val sheetState = rememberModalBottomSheetState(skipPartiallyExpanded = true)
    val scope = rememberCoroutineScope()
    var read by rememberSaveable { mutableStateOf(true) }

    ModalBottomSheet(onDismissRequest = { onAnswer(null) }, sheetState = sheetState) {
        Column(
            Modifier
                .fillMaxWidth()
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 24.dp)
                .navigationBarsPadding(),
        ) {
            Text(stringResource(R.string.export_markdown), style = MaterialTheme.typography.titleLarge)
            Spacer(Modifier.height(12.dp))
            // The row is the control, as in Settings, so a screen reader meets one labelled switch.
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier
                    .fillMaxWidth()
                    .heightIn(min = 48.dp)
                    .toggleable(value = read, role = Role.Switch, onValueChange = { read = it }),
            ) {
                Text(
                    stringResource(R.string.export_read_scans),
                    style = MaterialTheme.typography.bodyLarge,
                    modifier = Modifier.weight(1f),
                )
                Switch(checked = read, onCheckedChange = null)
            }
            Spacer(Modifier.height(4.dp))
            Text(
                if (pageCount == 1) stringResource(R.string.export_read_scans_body_one)
                else stringResource(R.string.export_read_scans_body_many, pageCount),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Spacer(Modifier.height(24.dp))
            Button(
                onClick = {
                    val answer = read
                    scope.launch { sheetState.hide() }.invokeOnCompletion { onAnswer(answer) }
                },
                modifier = Modifier.fillMaxWidth(),
            ) { Text(stringResource(R.string.export_action)) }
            Spacer(Modifier.height(16.dp))
        }
    }
}
