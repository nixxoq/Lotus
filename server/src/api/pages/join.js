'use strict';

const token = location.hash.slice(1);
const instructions = document.querySelector('#instructions');
if (!/^[A-Za-z0-9_-]{43}$/.test(token)) {
    instructions.textContent = 'This address does not contain an invitation.';
} else {
    const invite = document.querySelector('#invite');
    const open = document.querySelector('#open');
    const copy = document.querySelector('#copy');
    const status = document.querySelector('#status');
    const origin = location.origin;
    invite.value = origin + '/join#' + token;
    open.disabled = false;
    copy.disabled = false;

    open.addEventListener('click', () => {
        location.assign('localfirstkb://join?server=' + encodeURIComponent(origin) + '#' + token);
    });
    copy.addEventListener('click', async () => {
        try {
            await navigator.clipboard.writeText(invite.value);
            status.textContent = 'Invite link copied.';
        } catch {
            invite.focus();
            invite.select();
            status.textContent = 'Copy the selected link and paste it into Join shared vault.';
        }
    });
}
